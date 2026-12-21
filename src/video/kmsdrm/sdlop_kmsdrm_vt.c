/*
  SDLop - KMSDRM VT switch handling, split from sdlop_kmsdrm.c
  (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

/*
  SDLop - KMS/DRM video driver (Linux).

  A lean port of SDL3's kmsdrm backend, adapted to SDLop's architecture and
  extended with a zero-copy dumb-buffer software scanout (the wayland driver
  maps its shm buffer directly into the window surface; this driver does the
  same with dumb buffers, so pure software apps never need GBM or EGL).

  Two scanout paths per window:

  - software (default): double-buffered dumb buffers wrapped by an
    SDL_PIXELFORMAT_XRGB8888 surface (SDL_CreateSurfaceFrom, preallocated).
    SDL_UpdateWindowSurface = vsync page flip (drmModePageFlip) with a
    fallback to blocking drmModeSetCrtc when flips are unsupported or
    SDLOP_KMSDRM_NOFLIP=1 is set. No GL, no libgbm required.
  - GL (after SDL_GL_CreateContext): SDL3-style GBM surface + EGL + page
    flip. Requires libgbm + libEGL (dlopen-ed); created lazily so pure
    software apps work on GBM-less (e.g. no-virgl) setups.

  Environment hints:
    SDLOP_KMSDRM_DEVICE=<n|/dev/dri/cardN>  pick the DRM device (default: probe)
    SDLOP_KMSDRM_CONNECTOR=<substr>         pick the output by name, e.g. VGA, HDMI
    SDLOP_KMSDRM_NOFLIP=1                   never page flip; always drmModeSetCrtc
    SDLOP_KMSDRM_FLIP_TIMEOUT_MS=<n>        page flip wait timeout (default 1500)
    SDLOP_KMSDRM_REQUIRE_MASTER=0           do not require DRM master at startup
    SDLOP_KMSDRM_KEEP_MASTER=1              keep DRM master even when a Vulkan
                                            window asks for it (default: hand it
                                            over to VK_KHR_display)
    SDLOP_KMSDRM_VT_SWITCH=1                activate our VT on start; default is
                                            to render without switching so the
                                            user decides when to look
    $TTYNO=<n>                              run on tty<n> and switch to it
    SDLOP_KMSDRM_VT_TAKEOVER=0              leave the console alone entirely
                                            (KD_GRAPHICS/K_OFF/VT_PROCESS)
                                          (default: require it; SDL3 semantics)
    SDLOP_KMSDRM_DOUBLE_BUFFER=1           wait for the flip immediately after
                                          queueing it (GL path; SDL_HINT_VIDEO_DOUBLE_BUFFER)
    SDLOP_KMSDRM_ATOMIC=0                   never use DRM atomic modesetting; always the
                                          legacy drmModeSetCrtc/drmModePageFlip path
                                          (default: try atomic, fall back automatically)

  VRR is enabled automatically when the connector reports VRR_CAPABLE and is
  restored to its saved state on quit. Panel orientation is logged when set.
  VT switching (Ctrl+Alt+Fn) is handled with VT_PROCESS mode: scanout is torn
  down, the console goes back to KD_TEXT with its keyboard handler and the
  cursor plane is taken off on switch-away; presents are dropped until the
  acquire signal so the other VT keeps its terminal, and all of it is restored
  on switch-back. Starting never activates a VT on its own (SDLOP_KMSDRM_VT_SWITCH
  or $TTYNO ask for that): the picture appears on the VT the user is on.
  Vulkan windows (SDL_WINDOW_VULKAN) get a VK_KHR_display surface and own the
  output; the dumb/GL paths re-acquire master in kmsdrm_CreateWindow().

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE  /* for SIGRTMIN/SIGRTMAX in VT signal setup */
#endif

#include "sdlop_kmsdrm.h"
#include "internal/sdlop_vt.h"
#include "../sdlop_xcursor.h"
#include "../sdlop_gl_offload.h"
#include "../sdlop_vk_offload.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#ifdef __linux__
#include <sys/epoll.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <linux/netlink.h>
#include <sys/sysmacros.h>
#include <linux/major.h>
#endif
#include <unistd.h>
#if !defined(_MSC_VER) /* no <strings.h> on MSVC; sdlop_msvc_compat.h provides the macros */
#include <strings.h>
#endif
#include <stdarg.h>
#include <limits.h>



/* ------------------------------------------------------------------ */
/* VT switch handling (VT_PROCESS mode, ported from SDL3)              */
/* ------------------------------------------------------------------ */

#ifdef __linux__

/* number of the VT the user is looking at (0 when it cannot be read) */
 int kmsdrm_vt_active_number(int fd)
{
    struct vt_stat state;

    memset(&state, 0, sizeof(state));
    if (fd < 0 || ioctl(fd, VT_GETSTATE, &state) != 0) {
        return 0;
    }
    return (int)state.v_active;
}

 int kmsdrm_vt_console_fd = -1;
 int kmsdrm_vt_num = 0;           /* the VT we own (0 = unknown) */
static int kmsdrm_vt_saved_kbmode = -1;
static int kmsdrm_vt_release_sig = 0;
static int kmsdrm_vt_acquire_sig = 0;
static struct sigaction kmsdrm_vt_old_release;
static struct sigaction kmsdrm_vt_old_acquire;
int kmsdrm_vt_pipe[2] = { -1, -1 }; /* signal handler -> event loop */
static bool kmsdrm_vt_kb_off = false;   /* K_OFF is ours (a raw keyboard exists) */
static bool kmsdrm_vt_raw_attached = false; /* raw input delivers our key events */
 bool kmsdrm_vt_refused = false;  /* console already owned by another program */
/* Backup for a full self-pipe: the kernel waits for VT_RELDISP, so a dropped
 * byte must never lose a release/acquire request. */
static volatile sig_atomic_t kmsdrm_vt_release_pending = 0;
static volatile sig_atomic_t kmsdrm_vt_acquire_pending_sig = 0;

/* VT signals are delivered to whichever thread happens to be unblocked -
 * with several threads in the process this is not predictable, so a signalfd
 * alone could silently miss them (the kernel then waits forever for VT_RELDISP).
 * A self-pipe handler makes delivery thread-independent: every request is
 * written to a pipe that the event loop already polls, regardless of which
 * thread receives the signal. The signals are still published in
 * sdlop.vt_signals so SDLop's input threads can leave them to this handler. */
static void kmsdrm_vt_signal_handler(int signum)
{
    uint8_t byte = (uint8_t)signum;
    ssize_t r;
    /* Order matters: set the backup flag first, so a full pipe cannot lose
     * the request even if the write fails. */
    if (signum == kmsdrm_vt_release_sig) {
        kmsdrm_vt_release_pending = 1;
    } else if (signum == kmsdrm_vt_acquire_sig) {
        kmsdrm_vt_acquire_pending_sig = 1;
    }
    do {
        r = write(kmsdrm_vt_pipe[1], &byte, sizeof(byte));
    } while (r < 0 && errno == EINTR);
    (void)r;
}

static bool kmsdrm_vt_signal_free(int signum, struct sigaction *old_out)
{
    struct sigaction old;
    sigset_t blocked;
    memset(&old, 0, sizeof(old));
    if (sigaction(signum, NULL, &old) != 0) {
        return false;
    }
    if (old.sa_handler != SIG_DFL) {
        return false; /* someone owns it */
    }
    /* An app that blocks this signal for sigwait() would never run our
     * handler, leaving the kernel waiting forever for VT_RELDISP. */
    if (pthread_sigmask(SIG_SETMASK, NULL, &blocked) == 0 &&
        sigismember(&blocked, signum) == 1) {
        return false;
    }
    *old_out = old;
    return true;
}

static int kmsdrm_vt_find_free_signal(struct sigaction *old_out, int exclude)
{
#ifdef SIGRTMIN
    for (int signum = SIGRTMIN + 2; signum <= SIGRTMAX; ++signum) {
        if (signum == exclude) {
            continue;
        }
        if (kmsdrm_vt_signal_free(signum, old_out)) {
            return signum;
        }
    }
#endif
    if (exclude != SIGUSR1 && kmsdrm_vt_signal_free(SIGUSR1, old_out)) {
        return SIGUSR1;
    }
    if (exclude != SIGUSR2 && kmsdrm_vt_signal_free(SIGUSR2, old_out)) {
        return SIGUSR2;
    }
    return 0;
}

/* Install a self-pipe handler for both VT signals. No signal mask changes:
 * whichever thread receives the signal writes to the pipe polled by the
 * event loop, so a request can never be lost to another thread. */
static bool kmsdrm_vt_take_signals(int release_sig, int acquire_sig)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = kmsdrm_vt_signal_handler;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);

    if (pipe2(kmsdrm_vt_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        kmsdrm_vt_pipe[0] = kmsdrm_vt_pipe[1] = -1;
        return false;
    }
    if (sigaction(release_sig, &action, &kmsdrm_vt_old_release) != 0) {
        close(kmsdrm_vt_pipe[0]);
        close(kmsdrm_vt_pipe[1]);
        kmsdrm_vt_pipe[0] = kmsdrm_vt_pipe[1] = -1;
        return false;
    }
    if (sigaction(acquire_sig, &action, &kmsdrm_vt_old_acquire) != 0) {
        sigaction(release_sig, &kmsdrm_vt_old_release, NULL);
        close(kmsdrm_vt_pipe[0]);
        close(kmsdrm_vt_pipe[1]);
        kmsdrm_vt_pipe[0] = kmsdrm_vt_pipe[1] = -1;
        return false;
    }
    sdlop.vt_signals[0] = release_sig;
    sdlop.vt_signals[1] = acquire_sig;
    return true;
}

 void kmsdrm_vt_shutdown(void)
{
    kmsdrm_vt_release_pending = 0;
    kmsdrm_vt_acquire_pending_sig = 0;
    if (kmsdrm_vt_pipe[0] >= 0) {
        close(kmsdrm_vt_pipe[0]);
        close(kmsdrm_vt_pipe[1]);
        kmsdrm_vt_pipe[0] = kmsdrm_vt_pipe[1] = -1;
    }
    sdlop.vt_signals[0] = 0;
    sdlop.vt_signals[1] = 0;
    if (kmsdrm_vt_release_sig) {
        sigaction(kmsdrm_vt_release_sig, &kmsdrm_vt_old_release, NULL);
        kmsdrm_vt_release_sig = 0;
    }
    if (kmsdrm_vt_acquire_sig) {
        sigaction(kmsdrm_vt_acquire_sig, &kmsdrm_vt_old_acquire, NULL);
        kmsdrm_vt_acquire_sig = 0;
    }
    if (kmsdrm_vt_raw_attached) {
        SDLOP_RawInputDetachConsole();
        kmsdrm_vt_raw_attached = false;
    }
    if (kmsdrm_vt_console_fd >= 0) {
        if (kmsdrm_vt_kb_off && kmsdrm_vt_saved_kbmode >= 0) {
            ioctl(kmsdrm_vt_console_fd, KDSKBMODE, kmsdrm_vt_saved_kbmode);
            kmsdrm_vt_saved_kbmode = -1;
        }
        ioctl(kmsdrm_vt_console_fd, KDSETMODE, KD_TEXT);
        struct vt_mode mode;
        memset(&mode, 0, sizeof(mode));
        mode.mode = VT_AUTO;
        ioctl(kmsdrm_vt_console_fd, VT_SETMODE, &mode);
        close(kmsdrm_vt_console_fd);
        kmsdrm_vt_console_fd = -1;
    }
    kmsdrm_vt_kb_off = false;
}

 bool kmsdrm_vt_init(void)
{
    kmsdrm_vt_refused = false;
    /* VT selection:
     *   1. $TTYNO explicitly requests /dev/tty<N>;
     *   2. otherwise the controlling VT;
     *   3. otherwise the VT on screen (read through /dev/tty0);
     *   4. otherwise a free VT from VT_OPENQRY.
     * Activation is only requested when
     * SDLOP_KMSDRM_VT_SWITCH=1 or $TTYNO asked for it: by default the picture
     * is rendered on the console the user already has in front of them. */
    int fd = -1;
    char tty_dev[32];
    int vt_num = 0;         /* the VT we will own */
    bool want_switch = false;
    if (SDLOP_HintFlag("SDLOP_KMSDRM_VT_SWITCH", false)) {
        want_switch = true;
    }

    const char *tty_num_env = SDL_GetHint("TTYNO");
    if (tty_num_env && *tty_num_env) {
        char *endptr = NULL;
        unsigned long tty = strtoul(tty_num_env, &endptr, 10);
        if (tty == 0 || tty > 63 || !endptr || *endptr != '\0') {
            kmsdrm_log("KMSDRM: invalid $TTYNO '%s'; ignoring", tty_num_env);
        } else {
            vt_num = (int)tty;
            snprintf(tty_dev, sizeof(tty_dev), "/dev/tty%d", vt_num);
            fd = open(tty_dev, O_RDWR | O_NOCTTY | O_CLOEXEC);
            if (fd < 0) {
                kmsdrm_log("KMSDRM: failed to open $TTYNO console %s: %s", tty_dev, strerror(errno));
                vt_num = 0;
            } else {
                want_switch = true;
            }
        }
    }

    /* A background console app must keep its own controlling VT, not claim
       whichever VT somebody else happens to be looking at. */
    if (fd < 0) {
        int controlling = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
        unsigned int dev = 0;
        struct vt_mode mode;
        if (controlling >= 0 && ioctl(controlling, VT_GETMODE, &mode) == 0 &&
            ioctl(controlling, TIOCGDEV, &dev) == 0 && major(dev) == 4 &&
            minor(dev) > 0 && minor(dev) <= 63) {
            fd = controlling;
            vt_num = (int)minor(dev);
        } else if (controlling >= 0) {
            close(controlling);
        }
    }

    /* the VT the user is on: adopt it, never yank it */
    if (fd < 0) {
        const int tty0 = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (tty0 >= 0) {
            const int active = kmsdrm_vt_active_number(tty0);
            if (active > 0) {
                snprintf(tty_dev, sizeof(tty_dev), "/dev/tty%d", active);
                fd = open(tty_dev, O_RDWR | O_NOCTTY | O_CLOEXEC);
                if (fd < 0 && errno != ENOENT) {
                    kmsdrm_log("KMSDRM: cannot open the active VT %s: %s", tty_dev, strerror(errno));
                }
                if (fd >= 0) {
                    vt_num = active;
                } else {
                    /* the numbered node may be missing: /dev/tty0 targets the
                       active VT directly */
                    fd = tty0;
                    vt_num = active;
                }
            }
            if (fd != tty0) {
                close(tty0);
            }
        }
    }

    if (fd < 0) {
        /* no controlling console (e.g. ssh): allocate a free VT. This one does
           need a switch to be seen at all, so it is opt-in. */
        const int tty0 = open("/dev/tty0", O_RDWR | O_CLOEXEC);
        if (tty0 >= 0) {
            int free_vt = 0;
            if (ioctl(tty0, VT_OPENQRY, &free_vt) == 0 && free_vt > 0) {
                snprintf(tty_dev, sizeof(tty_dev), "/dev/tty%d", free_vt);
                fd = open(tty_dev, O_RDWR | O_NOCTTY | O_CLOEXEC);
                if (fd >= 0) {
                    vt_num = free_vt;
                    kmsdrm_log("KMSDRM: no controlling tty; allocated VT %d", vt_num);
                } else {
                    kmsdrm_log("KMSDRM: failed to open allocated VT console %s: %s",
                               tty_dev, strerror(errno));
                }
            } else {
                kmsdrm_log("KMSDRM: VT_OPENQRY on /dev/tty0 failed: %s", strerror(errno));
            }
            close(tty0);
        } else {
            kmsdrm_log("KMSDRM: no controlling tty and no /dev/tty0: %s", strerror(errno));
        }
    }
    if (fd < 0) {
        kmsdrm_log("KMSDRM: no VT console available; VT switching left to the kernel");
        return false;
    }
    char kbtype = 0;
    if (ioctl(fd, KDGKBTYPE, &kbtype) != 0 || (kbtype != KB_101 && kbtype != KB_84)) {
        close(fd);
        kmsdrm_log("KMSDRM: /dev/tty is not a keyboard console; VT switching left to the kernel");
        return false;
    }

    /* A graphics-mode VT or one driven in VT_PROCESS belongs to another
       program. Adopting it would put KD_TEXT and VT_AUTO on their screen when
       we leave, so leave the console alone instead. */
    {
        int mode = -1;
        struct vt_mode existing;
        memset(&existing, 0, sizeof(existing));
        if ((ioctl(fd, KDGETMODE, &mode) == 0 && mode == KD_GRAPHICS) ||
            (ioctl(fd, VT_GETMODE, &existing) == 0 && existing.mode == VT_PROCESS)) {
            close(fd);
            kmsdrm_vt_refused = true;
            kmsdrm_log("KMSDRM: VT is already owned by another program (mode=%d vt_mode=%d); "
                       "leaving the console alone", mode, (int)existing.mode);
            return false;
        }
    }

    kmsdrm_vt_release_sig = kmsdrm_vt_find_free_signal(&kmsdrm_vt_old_release, 0);
    kmsdrm_vt_acquire_sig = kmsdrm_vt_find_free_signal(&kmsdrm_vt_old_acquire,
                                                       kmsdrm_vt_release_sig);
    if (!kmsdrm_vt_release_sig || !kmsdrm_vt_acquire_sig) {
        close(fd); /* kmsdrm_vt_shutdown() only knows the installed console fd */
        kmsdrm_vt_shutdown();
        kmsdrm_log("KMSDRM: could not claim signals for VT switching; leaving VT_AUTO");
        return false;
    }
    if (!kmsdrm_vt_take_signals(kmsdrm_vt_release_sig, kmsdrm_vt_acquire_sig)) {
        close(fd);
        kmsdrm_vt_shutdown();
        return false;
    }

    struct vt_mode mode;
    memset(&mode, 0, sizeof(mode));
    mode.mode = VT_PROCESS;
    mode.relsig = (short)kmsdrm_vt_release_sig;
    mode.acqsig = (short)kmsdrm_vt_acquire_sig;
    mode.frsig = SIGIO;
    if (ioctl(fd, VT_SETMODE, &mode) < 0) {
        close(fd);
        kmsdrm_vt_shutdown();
        kmsdrm_log("KMSDRM: VT_SETMODE failed (%s); leaving VT_AUTO", strerror(errno));
        return false;
    }
    /* full graphics takeover (swa behavior): disable the kernel keyboard
     * handler so Ctrl-C etc. don't kill us, and switch the VT to graphics
     * mode so fbcon/text does not draw over us. Restored in
     * kmsdrm_vt_shutdown(). */
    {
        int kbmode = 0;
        if (ioctl(fd, KDGKBMODE, &kbmode) == 0) {
            kmsdrm_vt_saved_kbmode = kbmode;
            /* K_OFF also disables the kernel's own Ctrl+Alt+Fn, so it is only
               worth it when raw input can deliver the keys (and forward the
               chord) from here on. Without a raw keyboard the console keeps
               its handler and everything works as the user expects. */
            if (SDLOP_RawInputHasKeyboard()) {
                if (ioctl(fd, KDSKBMODE, K_OFF) == 0) {
                    kmsdrm_vt_kb_off = true;
                } else {
                    kmsdrm_log("KMSDRM: KDSKBMODE K_OFF failed: %s", strerror(errno));
                }
            } else {
                kmsdrm_log("KMSDRM: no raw keyboard (%s); leaving the console keyboard alone",
                           SDL_GetHint("SDLOP_DISABLE_RAW_INPUT") ? "raw input disabled" : "none found");
            }
        } else {
            kmsdrm_vt_saved_kbmode = -1;
            kmsdrm_log("KMSDRM: KDGKBMODE failed: %s", strerror(errno));
        }
        if (ioctl(fd, KDSETMODE, KD_GRAPHICS) != 0) {
            kmsdrm_log("KMSDRM: KDSETMODE KD_GRAPHICS failed: %s", strerror(errno));
        }
    }

    kmsdrm_vt_console_fd = fd;
    kmsdrm_vt_num = vt_num;
    if (kmsdrm_vt_kb_off) {
        SDLOP_RawInputAttachConsole(fd);
        kmsdrm_vt_raw_attached = true;
    }
    if (vt_num > 0 && want_switch) {
        /* VT_WAITACTIVE cannot be used here: the switch only completes once
           this process acknowledges it from the event loop, i.e. after
           SDL_PumpEvents(), so waiting now would deadlock. VT_ACTIVATE is
           asynchronous; the acquire request arrives on the signal pipe. */
        if (ioctl(fd, VT_ACTIVATE, vt_num) != 0) {
            kmsdrm_log("KMSDRM: could not switch to VT %d: %s", vt_num, strerror(errno));
        } else {
            kmsdrm_log("KMSDRM: switching to VT %d", vt_num);
        }
    } else if (vt_num > 0 && kmsdrm_vt_active_number(fd) != vt_num) {
        kmsdrm_log("KMSDRM: VT %d is not on screen; the picture appears when it is", vt_num);
    }
    kmsdrm_log("KMSDRM: VT switching handled (relsig=%d acqsig=%d)",
               kmsdrm_vt_release_sig, kmsdrm_vt_acquire_sig);
    return true;
}

/* release the current VT: free GL scanouts (GBM/EGL does not know we lost
 * the VT), keep the dumb buffers (they stay valid; the CRTC is simply
 * reprogrammed on switch-back), drop DRM master */
/* Hand the console back to the user: text mode and the keyboard handler they
   had. The VA switch flips these behind our back on switch-away, so restore
   them explicitly instead of relying on the kernel's own bookkeeping. */
static void kmsdrm_vt_console_release(void)
{
    if (kmsdrm_vt_console_fd < 0) {
        return;
    }
    if (kmsdrm_vt_raw_attached) {
        SDLOP_RawInputDetachConsole();
        kmsdrm_vt_raw_attached = false;
    }
    if (kmsdrm_vt_kb_off && kmsdrm_vt_saved_kbmode >= 0 &&
        ioctl(kmsdrm_vt_console_fd, KDSKBMODE, kmsdrm_vt_saved_kbmode) != 0) {
        kmsdrm_log("KMSDRM: KDSKBMODE restore failed: %s", strerror(errno));
    }
    if (ioctl(kmsdrm_vt_console_fd, KDSETMODE, KD_TEXT) != 0) {
        kmsdrm_log("KMSDRM: KDSETMODE KD_TEXT failed: %s", strerror(errno));
    }
}

/* Give the console back. The kernel is blocked in VT_RELDISP until this
 * returns, so nothing here may wait for a page flip, an app frame, or a GBM
 * teardown: that is the wlroots/libseat difference that caused the freezes.
 * GBM/EGL scanouts are left intact and reused on switch-back; present paths
 * check vt_active, so they cannot touch the CRTC while another VT is active. */
static void kmsdrm_vt_release(void)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    vid->vt_active = false;
    vid->vt_acquire_pending = false;

    /* detach every HW cursor (best effort; DRM master is still ours here) */
    for (int i = 0; i < vid->num_displays; i++) {
        KMSDRM_DisplayData *dd = &vid->displays[i];
        if (dd->connected && dd->cursor_visible) {
            kmsdrm_hide_cursor(dd);
        }
    }
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        KMSDRM_WindowData *windata = (KMSDRM_WindowData *)w->driverdata;
        if (!windata) {
            continue;
        }
        /* A flip still in flight keeps its cookie and buffers alive; it is
         * reaped by the event loop or waited for by the next present. */
        windata->crtc_programmed = false;
        windata->sw_front = -1;
        windata->sw_cursor_blended = false;
        windata->lost_master = true;
    }
    if (SDLOP_DRM_drmDropMaster) {
        SDLOP_DRM_drmDropMaster(vid->drm_fd);
    }
    kmsdrm_vt_console_release();
    if (kmsdrm_vt_console_fd >= 0 && ioctl(kmsdrm_vt_console_fd, VT_RELDISP, 1) != 0) {
        kmsdrm_log("KMSDRM: VT_RELDISP(1) failed: %s", strerror(errno));
    }
    kmsdrm_flip_reap(vid);
}

/* acquire the VT: take DRM master back; windows reprogram their CRTC on the
 * next present (software: drmModeSetCrtc; GL: lazily on next swap) */
static void kmsdrm_vt_console_take(void)
{
    if (kmsdrm_vt_console_fd < 0) {
        return;
    }
    if (kmsdrm_vt_kb_off) {
        const bool off = kmsdrm_vt_saved_kbmode >= 0 &&
                         ioctl(kmsdrm_vt_console_fd, KDSKBMODE, K_OFF) == 0;
        if (!off) {
            kmsdrm_log("KMSDRM: KDSKBMODE K_OFF failed: %s", strerror(errno));
        }
        if (off && !kmsdrm_vt_raw_attached) {
            SDLOP_RawInputAttachConsole(kmsdrm_vt_console_fd);
            kmsdrm_vt_raw_attached = true;
        }
    }
    if (ioctl(kmsdrm_vt_console_fd, KDSETMODE, KD_GRAPHICS) != 0) {
        kmsdrm_log("KMSDRM: KDSETMODE KD_GRAPHICS failed: %s", strerror(errno));
    }
}

/* Finish a successful VT acquire. Called from the signal handler path and
 * from PumpEvents when a master handover could not be completed immediately. */
 void kmsdrm_vt_finish_acquire(KMSDRM_DeviceData *vid)
{
    vid->vt_active = true;
    vid->vt_acquire_pending = false;
    /* the cursor plane was taken down on switch-away: put the sprite back
       (kmsdrm_refresh_cursors re-uploads the image and shows it when the
       pointer belongs to us again) */
    kmsdrm_refresh_cursors();
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        KMSDRM_WindowData *windata = (KMSDRM_WindowData *)w->driverdata;
        if (windata) {
            windata->lost_master = false;
            windata->crtc_programmed = false;
            /* swa: defer a draw request for every window after re-acquiring
             * the VT; we have no draw callback, so arm EXPOSED instead -
             * apps repaint on it instead of showing a stale/blank CRTC */
            KMSDRM_DeferEvent(w, KMSDRM_DEFER_DRAW);
        }
    }
}

static void kmsdrm_vt_acquire(void)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    kmsdrm_vt_console_take();
    if (!kmsdrm_ensure_master(vid)) {
        /* The VT is ours but the DRM device is not: stay inactive and retry
         * from PumpEvents. Never present over another master's screen. */
        kmsdrm_log("KMSDRM: VT acquired but DRM master could not be taken; retrying");
        vid->vt_active = false;
        vid->vt_acquire_pending = true;
    } else {
        kmsdrm_vt_finish_acquire(vid);
    }
    if (kmsdrm_vt_console_fd >= 0) {
        ioctl(kmsdrm_vt_console_fd, VT_RELDISP, VT_ACKACQ);
    }
}

 void kmsdrm_vt_check(void)
{
    if (kmsdrm_vt_pipe[0] < 0) {
        return;
    }
    /* The pipe is only a wakeup: the handler sets the sig_atomic_t flags
     * before writing, so a full pipe can never drop a request. */
    for (;;) {
        uint8_t byte = 0;
        ssize_t len = read(kmsdrm_vt_pipe[0], &byte, sizeof(byte));
        if (len <= 0) {
            if (len < 0 && errno != EAGAIN && errno != EINTR) {
                kmsdrm_log("KMSDRM: read from VT signal pipe failed: %s", strerror(errno));
            }
            break;
        }
    }
    const bool release = kmsdrm_vt_release_pending != 0;
    const bool acquire = kmsdrm_vt_acquire_pending_sig != 0;
    kmsdrm_vt_release_pending = 0;
    kmsdrm_vt_acquire_pending_sig = 0;
    /* Release must be acknowledged before the acquire can arrive. */
    if (release) {
        kmsdrm_log("KMSDRM: VT release requested");
        kmsdrm_vt_release();
    }
    if (acquire) {
        kmsdrm_log("KMSDRM: VT acquire requested");
        kmsdrm_vt_acquire();
    }
}

#else /* !__linux__ */

/* No VT subsystem: KMSDRM renders directly, so kmsdrm_Init() keeps
 * vt_active = true. These stubs only need to satisfy the shared code. */
static int kmsdrm_vt_signal_fd = -1;
int kmsdrm_vt_pipe[2] = { -1, -1 };
 int kmsdrm_vt_num = 0;
 int kmsdrm_vt_console_fd = -1;
 bool kmsdrm_vt_refused = false;

 int kmsdrm_vt_active_number(int fd)
{
    (void)fd;
    return 0;
}

 bool kmsdrm_vt_init(void)
{
    return false;
}

 void kmsdrm_vt_shutdown(void)
{
}

 void kmsdrm_vt_check(void)
{
}

 void kmsdrm_vt_finish_acquire(KMSDRM_DeviceData *vid)
{
    (void)vid;
}

#endif /* __linux__ */

/* Arm deferred window notifications (swa pml_defer): the event is NOT sent
 * synchronously; KMSDRM_FlushDeferred() delivers it at the end of the
 * current pump, coalescing repeated arms into a single event. */
void KMSDRM_DeferEvent(SDL_Window *window, uint32_t bits)
{
    KMSDRM_WindowData *windata = window ? (KMSDRM_WindowData *)window->driverdata : NULL;
    if (!windata) {
        return;
    }
    windata->defer_events |= bits;
}

/* One-shot dispatch of armed deferred bits; each window emits at most one
 * event per bit per pump, with the window's current dims. */
void KMSDRM_FlushDeferred(void)
{
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        KMSDRM_WindowData *windata = (KMSDRM_WindowData *)w->driverdata;
        if (!windata || !windata->defer_events) {
            continue;
        }
        uint32_t bits = windata->defer_events;
        windata->defer_events = 0;
        if (bits & KMSDRM_DEFER_SIZE) {
            SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_RESIZED, w->w, w->h);
            SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, w->w, w->h);
        }
        if (bits & KMSDRM_DEFER_DRAW) {
            SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_EXPOSED, 0, 0);
        }
    }
}

