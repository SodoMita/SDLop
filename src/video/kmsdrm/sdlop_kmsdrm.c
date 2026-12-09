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

static KMSDRM_DeviceData kmsdrm;

static void kmsdrm_destroy_dumb(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata);
static void kmsdrm_flip_reap(KMSDRM_DeviceData *vid);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int env_int(const char *name, int fallback)
{
    const char *v = SDL_GetHint(name);
    if (!v || !*v) {
        return fallback;
    }
    errno = 0;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (errno || end == v || (end && *end)) {
        return fallback;
    }
    return (int)n;
}

static void kmsdrm_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SDL_LogMessage(SDL_LOG_CATEGORY_VIDEO, SDL_LOG_PRIORITY_INFO, "%s", buf);
}

static int flip_timeout_ms(void)
{
    int t = env_int("SDLOP_KMSDRM_FLIP_TIMEOUT_MS", 1500);
    return t < 50 ? 50 : t;
}

static bool is_permission_error(int err)
{
    return err == EPERM || err == EACCES;
}

/* SDL3's SDL_HINT_KMSDRM_REQUIRE_DRM_MASTER semantics: default to requiring
 * DRM master (probing skips cards that cannot be mastered, startup fails
 * with a clear error otherwise). Set SDLOP_KMSDRM_REQUIRE_MASTER=0 to opt
 * out and get the historical warn-and-continue behavior. */
static bool kmsdrm_require_master(void)
{
    return SDLOP_HintFlag("SDLOP_KMSDRM_REQUIRE_MASTER", true);
}


/* ------------------------------------------------------------------ */
/* DRM master                                                          */
/* ------------------------------------------------------------------ */

/* Vulkan normally takes DRM master; this opt-out keeps it on our fd. */
static bool kmsdrm_keep_master(void)
{
    return SDLOP_HintFlag("SDLOP_KMSDRM_KEEP_MASTER", false);
}

/* Re-acquire DRM master after a VT switch or Vulkan handover. */
bool kmsdrm_ensure_master(KMSDRM_DeviceData *vid)
{
    if (vid->drm_fd < 0) {
        vid->drm_fd = open(vid->devpath, O_RDWR | O_CLOEXEC);
        if (vid->drm_fd < 0) {
            return false;
        }
    }
    if (SDLOP_DRM_drmSetMaster) {
        /* EINVAL means "this fd is already master"; any other failure means
         * we do not own the device and must not touch the CRTC. */
        if (SDLOP_DRM_drmSetMaster(vid->drm_fd) != 0 && errno != EINVAL) {
            return false;
        }
    }
    if (SDLOP_DRM_drmAuthMagic && SDLOP_DRM_drmAuthMagic(vid->drm_fd, 0) == -EACCES) {
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* KMS object properties (VRR / panel orientation), ported from SDL3   */
/* ------------------------------------------------------------------ */

/* find the prop_id of the property `name` among `props` (frees nothing) */
static uint32_t kmsdrm_prop_id(int fd, drmModeObjectPropertiesPtr props, const char *name)
{
    uint32_t prop_id = 0;
    if (!SDLOP_DRM_drmModeGetProperty) {
        return 0;
    }
    for (uint32_t i = 0; !prop_id && i < props->count_props; ++i) {
        drmModePropertyPtr drm_prop = SDLOP_DRM_drmModeGetProperty(fd, props->props[i]);
        if (!drm_prop) {
            continue;
        }
        if (strcmp(drm_prop->name, name) == 0) {
            prop_id = drm_prop->prop_id;
        }
        SDLOP_DRM_drmModeFreeProperty(drm_prop);
    }
    return prop_id;
}

/* read the raw value of property `name` on `object_id`/`object_type`;
 * returns false if the property does not exist */
static bool kmsdrm_prop_get_value(int fd, uint32_t object_id, uint32_t object_type,
                                  const char *name, uint64_t *value)
{
    if (!SDLOP_DRM_drmModeObjectGetProperties || !SDLOP_DRM_drmModeFreeObjectProperties) {
        return false;
    }
    drmModeObjectPropertiesPtr props =
        SDLOP_DRM_drmModeObjectGetProperties(fd, object_id, object_type);
    if (!props) {
        return false;
    }
    bool found = false;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyPtr drm_prop = SDLOP_DRM_drmModeGetProperty(fd, props->props[i]);
        if (!drm_prop) {
            continue;
        }
        if (strcmp(drm_prop->name, name) == 0) {
            *value = props->prop_values[i];
            found = true;
        }
        SDLOP_DRM_drmModeFreeProperty(drm_prop);
        if (found) {
            break;
        }
    }
    SDLOP_DRM_drmModeFreeObjectProperties(props);
    return found;
}

/* set a property on an object; best effort (caller holds DRM master) */
static void kmsdrm_prop_set_value(int fd, uint32_t object_id, uint32_t object_type,
                                  const char *name, uint64_t value)
{
    if (!SDLOP_DRM_drmModeObjectGetProperties || !SDLOP_DRM_drmModeObjectSetProperty) {
        return;
    }
    drmModeObjectPropertiesPtr props =
        SDLOP_DRM_drmModeObjectGetProperties(fd, object_id, object_type);
    if (!props) {
        return;
    }
    uint32_t prop_id = kmsdrm_prop_id(fd, props, name);
    SDLOP_DRM_drmModeFreeObjectProperties(props);
    if (prop_id) {
        SDLOP_DRM_drmModeObjectSetProperty(fd, object_id, object_type, prop_id, value);
    }
}

static bool kmsdrm_connector_check_vrr_capable(int fd, uint32_t connector_id, const char *name)
{
    uint64_t value = 0;
    if (!kmsdrm_prop_get_value(fd, connector_id, DRM_MODE_OBJECT_CONNECTOR, name, &value)) {
        return false;
    }
    return value != 0;
}

static bool KMSDRM_CrtcGetVrr(int fd, uint32_t crtc_id)
{
    uint64_t value = 0;
    if (!kmsdrm_prop_get_value(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED", &value)) {
        return false;
    }
    return value != 0;
}

static void KMSDRM_CrtcSetVrr(int fd, uint32_t crtc_id, bool enabled)
{
    kmsdrm_prop_set_value(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED", enabled ? 1 : 0);
}

/* panel orientation is a *connector* property ("panel orientation"), enum
 * valued; map it to degrees (0 = unknown/normal). SDLop has no display
 * properties API, so the value is stored on the display and logged. */
static int KMSDRM_ConnectorGetOrientation(int fd, uint32_t connector_id)
{
    if (!SDLOP_DRM_drmModeObjectGetProperties || !SDLOP_DRM_drmModeGetProperty
        || !SDLOP_DRM_drmModeFreeProperty || !SDLOP_DRM_drmModeFreeObjectProperties) {
        return 0;
    }
    drmModeObjectPropertiesPtr props =
        SDLOP_DRM_drmModeObjectGetProperties(fd, connector_id, DRM_MODE_OBJECT_CONNECTOR);
    if (!props) {
        return 0;
    }
    int orientation = 0;
    bool done = false;
    for (uint32_t i = 0; i < props->count_props && !done; ++i) {
        drmModePropertyPtr drm_prop = SDLOP_DRM_drmModeGetProperty(fd, props->props[i]);
        if (!drm_prop) {
            continue;
        }
        if (strcmp(drm_prop->name, "panel orientation") == 0
            && (drm_prop->flags & DRM_MODE_PROP_ENUM)) {
            /* match the *current* value against the enum list (SDL3 reads
             * enums[0] which is not necessarily the current one) */
            for (int j = 0; j < drm_prop->count_enums; ++j) {
                if (drm_prop->enums[j].value == props->prop_values[i]) {
                    if (strcmp(drm_prop->enums[j].name, "Upside Down") == 0) {
                        orientation = 180;
                    } else if (strcmp(drm_prop->enums[j].name, "Left Side Up") == 0) {
                        orientation = 90;
                    } else if (strcmp(drm_prop->enums[j].name, "Right Side Up") == 0) {
                        orientation = 270;
                    }
                    break;
                }
            }
            done = true;
        }
        SDLOP_DRM_drmModeFreeProperty(drm_prop);
    }
    SDLOP_DRM_drmModeFreeObjectProperties(props);
    return orientation;
}

static void kmsdrm_hide_cursor(KMSDRM_DisplayData *dd); /* defined below with the cursor code */
static void kmsdrm_blend_sw_cursor(KMSDRM_WindowData *windata);

/* ------------------------------------------------------------------ */
/* VT switch handling (VT_PROCESS mode, ported from SDL3)              */
/* ------------------------------------------------------------------ */

static void kmsdrm_cursor_dumb_free(KMSDRM_DisplayData *dd);
static void kmsdrm_refresh_cursors(void);

#ifdef __linux__

/* number of the VT the user is looking at (0 when it cannot be read) */
static int kmsdrm_vt_active_number(int fd)
{
    struct vt_stat state;

    memset(&state, 0, sizeof(state));
    if (fd < 0 || ioctl(fd, VT_GETSTATE, &state) != 0) {
        return 0;
    }
    return (int)state.v_active;
}

static int kmsdrm_vt_console_fd = -1;
static int kmsdrm_vt_num = 0;           /* the VT we own (0 = unknown) */
static int kmsdrm_vt_saved_kbmode = -1;
static int kmsdrm_vt_release_sig = 0;
static int kmsdrm_vt_acquire_sig = 0;
static struct sigaction kmsdrm_vt_old_release;
static struct sigaction kmsdrm_vt_old_acquire;
static int kmsdrm_vt_pipe[2] = { -1, -1 }; /* signal handler -> event loop */
static bool kmsdrm_vt_kb_off = false;   /* K_OFF is ours (a raw keyboard exists) */
static bool kmsdrm_vt_raw_attached = false; /* raw input delivers our key events */
static bool kmsdrm_vt_refused = false;  /* console already owned by another program */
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

static void kmsdrm_vt_shutdown(void)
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

static bool kmsdrm_vt_init(void)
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
static void kmsdrm_vt_finish_acquire(KMSDRM_DeviceData *vid)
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

static void kmsdrm_vt_check(void)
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
static int kmsdrm_vt_pipe[2] = { -1, -1 };
static int kmsdrm_vt_num = 0;
static int kmsdrm_vt_console_fd = -1;
static bool kmsdrm_vt_refused = false;

static int kmsdrm_vt_active_number(int fd)
{
    (void)fd;
    return 0;
}

static bool kmsdrm_vt_init(void)
{
    return false;
}

static void kmsdrm_vt_shutdown(void)
{
}

static void kmsdrm_vt_check(void)
{
}

static void kmsdrm_vt_finish_acquire(KMSDRM_DeviceData *vid)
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

/* ------------------------------------------------------------------ */
/* Device probing                                                      */
/* ------------------------------------------------------------------ */

/* Returns a heap-allocated path of a usable DRM device, or NULL. */
static char *kmsdrm_find_device(void)
{
    const char *hint = SDL_GetHint("SDLOP_KMSDRM_DEVICE");
    if (hint && *hint) {
        char *path = malloc(64);
        if (!path) {
            return NULL;
        }
        if (hint[0] == '/') {
            snprintf(path, 64, "%s", hint);
        } else {
            snprintf(path, 64, "/dev/dri/card%s", hint);
        }
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            SDL_SetError("SDLOP_KMSDRM_DEVICE=%s: %s", path, strerror(errno));
            free(path);
            return NULL;
        }
        close(fd);
        return path;
    }

    DIR *folder = opendir("/dev/dri");
    if (!folder) {
        SDL_SetError("Cannot open /dev/dri (no DRM devices?)");
        return NULL;
    }

    /* gather cardN indices; readdir order is arbitrary, so probe in
     * ascending numeric order (primary GPU first, matching PCI order) */
    int indices[64];
    int count = 0;
    struct dirent *res;
    while ((res = readdir(folder)) != NULL && count < 64) {
        if (strncmp(res->d_name, "card", 4) != 0) {
            continue;
        }
        const char *digits = res->d_name + 4;
        if (*digits == '\0') {
            continue;
        }
        bool all_digits = true;
        for (const char *p = digits; *p; p++) {
            if (*p < '0' || *p > '9') {
                all_digits = false;
                break;
            }
        }
        if (!all_digits) {
            continue;
        }
        int idx = atoi(digits);
        int i = count;
        while (i > 0 && indices[i - 1] > idx) {
            indices[i] = indices[i - 1];
            i--;
        }
        indices[i] = idx;
        count++;
    }
    closedir(folder);

    char *best = NULL;
    for (int i = 0; i < count && !best; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/dri/card%d", indices[i]);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue; /* skip unusable cards (render nodes etc.) */
        }
        drmModeRes *res_mode = SDLOP_DRM_drmModeGetResources(fd);
        if (res_mode) {
            bool usable = res_mode->count_connectors > 0 && res_mode->count_crtcs > 0;
            bool has_connected = false;
            for (int j = 0; j < res_mode->count_connectors && usable; j++) {
                drmModeConnector *conn = SDLOP_DRM_drmModeGetConnector(fd, res_mode->connectors[j]);
                if (!conn) {
                    continue;
                }
                if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
                    has_connected = true;
                }
                SDLOP_DRM_drmModeFreeConnector(conn);
            }
            if (usable && has_connected && kmsdrm_require_master()
                && SDLOP_DRM_drmSetMaster && SDLOP_DRM_drmAuthMagic) {
                /* SDL3's SDL_HINT_KMSDRM_REQUIRE_DRM_MASTER: do not pick a
                 * card we cannot become master on. Master is re-acquired in
                 * kmsdrm_CreateWindow() (and released at the end of init). */
                SDLOP_DRM_drmSetMaster(fd);
                if (SDLOP_DRM_drmAuthMagic(fd, 0) == -EACCES) {
                    has_connected = false;
                }
            }
            if (usable && has_connected) {
                best = strdup(path);
            }
            SDLOP_DRM_drmModeFreeResources(res_mode);
        }
        close(fd);
    }

    if (!best) {
        SDL_SetError("No usable DRM device found in /dev/dri");
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* Display init / teardown                                             */
/* ------------------------------------------------------------------ */

static void kmsdrm_connector_name(KMSDRM_DisplayData *dd, drmModeConnector *connector)
{
    const char *type = NULL;
    if (SDLOP_DRM_drmModeGetConnectorTypeName) {
        type = SDLOP_DRM_drmModeGetConnectorTypeName(connector->connector_type);
    }
    if (type) {
        snprintf(dd->name, sizeof(dd->name), "%s-%u", type, connector->connector_type_id);
    } else {
        snprintf(dd->name, sizeof(dd->name), "connector-%u", connector->connector_id);
    }
}

static bool kmsdrm_crtc_in_use(const uint32_t *used, int n, uint32_t crtc_id)
{
    for (int i = 0; i < n; i++) {
        if (used[i] == crtc_id) {
            return true;
        }
    }
    return false;
}

/* Pick a CRTC for an encoder: the encoder's current CRTC when it is free,
 * else the first possible CRTC not used by another display, else the
 * encoder's current CRTC (forced sharing), else any possible CRTC. */
static bool kmsdrm_pick_crtc(drmModeRes *resources, drmModeEncoder *encoder,
                             const uint32_t *used_crtcs, int num_used,
                             uint32_t *crtc_id_out)
{
    if (encoder->crtc_id && !kmsdrm_crtc_in_use(used_crtcs, num_used, encoder->crtc_id)) {
        *crtc_id_out = encoder->crtc_id;
        return true;
    }
    for (int i = 0; i < resources->count_crtcs; i++) {
        if ((encoder->possible_crtcs & (1 << i)) &&
            !kmsdrm_crtc_in_use(used_crtcs, num_used, resources->crtcs[i])) {
            *crtc_id_out = resources->crtcs[i];
            return true;
        }
    }
    if (encoder->crtc_id) {
        *crtc_id_out = encoder->crtc_id; /* forced sharing */
        return true;
    }
    for (int i = 0; i < resources->count_crtcs; i++) {
        if (encoder->possible_crtcs & (1 << i)) {
            *crtc_id_out = resources->crtcs[i];
            return true;
        }
    }
    return false;
}

static SDL_DisplayOrientation kmsdrm_orientation_from_degrees(int degrees)
{
    switch (degrees) {
    case 90:  return SDL_ORIENTATION_PORTRAIT;
    case 180: return SDL_ORIENTATION_LANDSCAPE_FLIPPED;
    case 270: return SDL_ORIENTATION_PORTRAIT_FLIPPED;
    default:  return SDL_ORIENTATION_LANDSCAPE;
    }
}

/* Initialize one display from an already-connected connector with modes.
 * On success `dd` owns connector+crtc and *used_crtcs gains the CRTC.
 * On failure everything is freed and an error is logged. */
static bool kmsdrm_init_display_one(KMSDRM_DeviceData *vid,
                                    drmModeRes *resources,
                                    drmModeConnector *connector, /* borrowed */
                                    const uint32_t *used_crtcs, int num_used,
                                    KMSDRM_DisplayData *dd)
{
    int fd = vid->drm_fd;
    drmModeEncoder *encoder = NULL;
    drmModeCrtc *crtc = NULL;
    bool result = false;

    memset(dd, 0, sizeof(*dd));
    dd->connected = true;
    dd->display_id = 0;

    /* Find the connector's current encoder, else the first supported one
     * (preferring encoders with a free possible CRTC). */
    for (int i = 0; i < resources->count_encoders; i++) {
        encoder = SDLOP_DRM_drmModeGetEncoder(fd, resources->encoders[i]);
        if (encoder && encoder->encoder_id == connector->encoder_id) {
            break;
        }
        if (encoder) {
            SDLOP_DRM_drmModeFreeEncoder(encoder);
            encoder = NULL;
        }
    }
    if (!encoder) {
        drmModeEncoder *fallback = NULL;
        for (int i = 0; i < resources->count_encoders; i++) {
            drmModeEncoder *e = SDLOP_DRM_drmModeGetEncoder(fd, resources->encoders[i]);
            if (!e) {
                continue;
            }
            bool supported = false;
            for (int j = 0; j < connector->count_encoders; j++) {
                if (connector->encoders[j] == e->encoder_id) {
                    supported = true;
                    break;
                }
            }
            if (!supported) {
                SDLOP_DRM_drmModeFreeEncoder(e);
                continue;
            }
            uint32_t crtc_id = 0;
            if (kmsdrm_pick_crtc(resources, e, used_crtcs, num_used, &crtc_id) &&
                !kmsdrm_crtc_in_use(used_crtcs, num_used, crtc_id)) {
                encoder = e; /* an encoder with a free CRTC wins */
                break;
            }
            if (!fallback) {
                fallback = e;
            } else {
                SDLOP_DRM_drmModeFreeEncoder(e);
            }
        }
        if (!encoder) {
            encoder = fallback;
        }
    }
    if (!encoder) {
        kmsdrm_log("KMSDRM: no encoder found for connector %u", connector->connector_id);
        goto cleanup;
    }

    /* Find a CRTC for the encoder */
    {
        uint32_t crtc_id = 0;
        if (!kmsdrm_pick_crtc(resources, encoder, used_crtcs, num_used, &crtc_id)) {
            kmsdrm_log("KMSDRM: no CRTC found for connector %u", connector->connector_id);
            goto cleanup;
        }
        crtc = SDLOP_DRM_drmModeGetCrtc(fd, crtc_id);
    }
    if (!crtc) {
        kmsdrm_log("KMSDRM: drmModeGetCrtc failed for connector %u", connector->connector_id);
        goto cleanup;
    }

    /* Save the current CRTC configuration so we can restore it on quit. */
    dd->original_mode = crtc->mode;
    dd->original_fb_id = crtc->buffer_id;
    if (crtc->mode_valid == 0 || crtc->mode.hdisplay == 0) {
        memset(&dd->original_mode, 0, sizeof(dd->original_mode));
    }

    /* Initial display mode: the CRTC's current mode if sane, else the
     * preferred (or largest) connector mode. */
    if (crtc->mode_valid && crtc->mode.hdisplay > 0) {
        dd->mode = crtc->mode;
    } else {
        drmModeModeInfo *pref = NULL;
        for (int i = 0; i < connector->count_modes; i++) {
            drmModeModeInfo *m = &connector->modes[i];
            if (m->type & DRM_MODE_TYPE_PREFERRED) {
                pref = m;
                break;
            }
            if (!pref || (m->hdisplay * m->vdisplay) > (pref->hdisplay * pref->vdisplay)) {
                pref = m;
            }
        }
        if (!pref) {
            kmsdrm_log("KMSDRM: connector %u has no display modes", connector->connector_id);
            goto cleanup;
        }
        dd->mode = *pref;
    }

    dd->connector = connector; /* takes ownership */
    dd->crtc = crtc;
    crtc = NULL;
    kmsdrm_connector_name(dd, dd->connector);

    /* VRR: save the CRTC's current state; enable it if the connector says
     * it can do variable refresh rate (SDL3 behavior). Restored on quit. */
    dd->saved_vrr = KMSDRM_CrtcGetVrr(fd, dd->crtc->crtc_id);
    dd->vrr_enabled = false;
    if (kmsdrm_connector_check_vrr_capable(fd, dd->connector->connector_id, "VRR_CAPABLE")) {
        KMSDRM_CrtcSetVrr(fd, dd->crtc->crtc_id, true);
        dd->vrr_enabled = true;
        kmsdrm_log("KMSDRM: enabling VRR (connector reports VRR_CAPABLE)");
    }

    /* panel orientation (connector property); SDLop has no display
     * properties API, so the value is stored on the display (it is also
     * reported through SDL_GetNaturalDisplayOrientation) and logged. */
    dd->panel_orientation_degrees =
        KMSDRM_ConnectorGetOrientation(fd, dd->connector->connector_id);
    if (dd->panel_orientation_degrees != 0) {
        kmsdrm_log("KMSDRM: panel orientation: %d degrees",
                   dd->panel_orientation_degrees);
    }

    /* atomic modesetting probe: sets the client cap, finds the CRTC's
     * primary plane and caches the property ids. Never fatal - on any
     * failure the driver silently keeps the legacy path. */
    KMSDRM_AtomicTryInit(vid, dd);
    KMSDRM_LogPlanes(vid, dd);

    result = true;

cleanup:
    if (encoder) {
        SDLOP_DRM_drmModeFreeEncoder(encoder);
    }
    if (crtc) {
        SDLOP_DRM_drmModeFreeCrtc(crtc);
    }
    if (!result) {
        /* leave `dd` inert and disconnected; the caller keeps `connector` */
        memset(dd, 0, sizeof(*dd));
    }
    return result;
}

/* Initialize every connected connector as its own display (multi-display
 * support, like SDL3). SDLOP_KMSDRM_CONNECTOR limits this to a single
 * (matching) connector. */
/* Register every connector mode as an exclusive fullscreen mode of the
 * display (SDL3 behavior); the desktop mode is registered by
 * SDLOP_AddDisplay itself. */
static void kmsdrm_register_fullscreen_modes(KMSDRM_DisplayData *dd)
{
    drmModeConnector *conn = dd->connector;
    if (!dd->display_id || !conn) {
        return;
    }
    for (int i = 0; i < conn->count_modes; i++) {
        const drmModeModeInfo *m = &conn->modes[i];
        SDL_DisplayMode mode = { 0 };
        uint32_t mhz = (uint32_t)KMSDRM_ModeRefreshMHz(m);
        mode.displayID = dd->display_id;
        mode.format = SDL_PIXELFORMAT_ARGB8888;
        mode.w = (int)m->hdisplay;
        mode.h = (int)m->vdisplay;
        mode.pixel_density = 1.0f;
        if (mhz > 0) {
            mode.refresh_rate = mhz / 1000.0f;
            mode.refresh_rate_numerator = mhz;
            mode.refresh_rate_denominator = 1000;
        }
        SDLOP_AddFullscreenDisplayMode(dd->display_id, &mode);
    }
}

/* Publish the display properties SDL3 exposes for KMSDRM backends.
 * HDR is reported as false (SDLop has no HDR headroom source yet). */
static void kmsdrm_publish_display_props(KMSDRM_DisplayData *dd)
{
    if (!dd->display_id) {
        return;
    }
    SDL_PropertiesID props = SDL_GetDisplayProperties(dd->display_id);
    if (!props) {
        return;
    }
    SDL_SetBooleanProperty(props, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
    if (dd->panel_orientation_degrees != 0) {
        SDL_SetNumberProperty(props, SDL_PROP_DISPLAY_KMSDRM_PANEL_ORIENTATION_NUMBER,
                              dd->panel_orientation_degrees);
    }
}

static bool kmsdrm_init_displays(void)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    drmModeRes *resources = NULL;
    bool result = false;
    uint32_t used_crtcs[SDLOP_MAX_DISPLAYS];
    int num_used = 0;

    resources = SDLOP_DRM_drmModeGetResources(vid->drm_fd);
    if (!resources) {
        SDL_SetError("drmModeGetResources failed");
        goto cleanup;
    }

    const char *filter = SDL_GetHint("SDLOP_KMSDRM_CONNECTOR");
    drmModeConnector *first = NULL; /* fallback when the filter matches nothing */

    vid->num_displays = 0;
    for (int i = 0; i < resources->count_connectors; i++) {
        drmModeConnector *conn = SDLOP_DRM_drmModeGetConnector(vid->drm_fd, resources->connectors[i]);
        if (!conn) {
            continue;
        }
        if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes == 0) {
            SDLOP_DRM_drmModeFreeConnector(conn);
            continue;
        }
        bool match = true;
        char name[64];
        if (filter && *filter) {
            const char *type = SDLOP_DRM_drmModeGetConnectorTypeName
                ? SDLOP_DRM_drmModeGetConnectorTypeName(conn->connector_type) : "connector";
            snprintf(name, sizeof(name), "%s-%u", type, conn->connector_type_id);
            match = strcasestr(name, filter) != NULL;
        }
        if (!match) {
            if (!first) {
                first = conn;
            } else {
                SDLOP_DRM_drmModeFreeConnector(conn);
            }
            continue;
        }
        if (vid->num_displays >= SDLOP_MAX_DISPLAYS) {
            SDLOP_DRM_drmModeFreeConnector(conn);
            continue;
        }
        KMSDRM_DisplayData *dd = &vid->displays[vid->num_displays];
        if (!kmsdrm_init_display_one(vid, resources, conn, used_crtcs, num_used, dd)) {
            SDLOP_DRM_drmModeFreeConnector(conn);
            continue; /* keep scanning other connectors */
        }
        uint32_t mhz = (uint32_t)KMSDRM_ModeRefreshMHz(&dd->mode);
        dd->display_id = SDLOP_AddDisplay(dd->name,
                                          (int)dd->mode.hdisplay, (int)dd->mode.vdisplay,
                                          (int)mhz,
                                          kmsdrm_orientation_from_degrees(dd->panel_orientation_degrees),
                                          dd, sdlop.init_done);
        used_crtcs[num_used++] = dd->crtc->crtc_id;
        kmsdrm_register_fullscreen_modes(dd);
        kmsdrm_publish_display_props(dd);
        vid->num_displays++;
        kmsdrm_log("KMSDRM: display %d: %s on %s (%dx%d, %d modes)",
                   vid->num_displays - 1, dd->name, vid->devpath,
                   dd->mode.hdisplay, dd->mode.vdisplay,
                   dd->connector->count_modes);
    }

    /* Filter requested but matched nothing: fall back to the first usable
     * connector (historical behavior), with a warning. */
    if (vid->num_displays == 0 && first) {
        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                    "KMSDRM: no connector matched SDLOP_KMSDRM_CONNECTOR=%s; using first usable",
                    filter);
        KMSDRM_DisplayData *dd = &vid->displays[0];
        if (kmsdrm_init_display_one(vid, resources, first, used_crtcs, num_used, dd)) {
            uint32_t mhz = (uint32_t)KMSDRM_ModeRefreshMHz(&dd->mode);
            dd->display_id = SDLOP_AddDisplay(dd->name,
                                              (int)dd->mode.hdisplay, (int)dd->mode.vdisplay,
                                              (int)mhz,
                                              kmsdrm_orientation_from_degrees(dd->panel_orientation_degrees),
                                              dd, sdlop.init_done);
            kmsdrm_register_fullscreen_modes(dd);
            kmsdrm_publish_display_props(dd);
            vid->num_displays = 1;
        } else {
            SDLOP_DRM_drmModeFreeConnector(first);
        }
    } else if (first) {
        SDLOP_DRM_drmModeFreeConnector(first);
    }

    if (vid->num_displays == 0) {
        SDL_SetError("No connected connector%s%s",
                     SDL_GetHint("SDLOP_KMSDRM_CONNECTOR") ? " matching SDLOP_KMSDRM_CONNECTOR=" : "",
                     SDL_GetHint("SDLOP_KMSDRM_CONNECTOR") ? SDL_GetHint("SDLOP_KMSDRM_CONNECTOR") : "");
        goto cleanup;
    }

    /* plane formats union is computed per display on demand; nothing here */

    result = true;

cleanup:
    if (resources) {
        SDLOP_DRM_drmModeFreeResources(resources);
    }
    return result;
}

/* Restore a CRTC to its original mode (fbcon's buffer usually survives).
 * Best effort: failures are logged, not fatal. */
static void kmsdrm_restore_original_mode(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd)
{
    if (vid->drm_fd < 0 || !dd->crtc) {
        return;
    }
    drmModeModeInfo restore = dd->original_mode;
    uint32_t fb = dd->original_fb_id;
    if (restore.hdisplay == 0) {
        /* original CRTC had no mode: use the preferred connector mode */
        if (dd->connector && dd->connector->count_modes > 0) {
            restore = dd->connector->modes[0];
            for (int i = 0; i < dd->connector->count_modes; i++) {
                if (dd->connector->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
                    restore = dd->connector->modes[i];
                    break;
                }
            }
        }
    }
    if (fb != 0 && restore.hdisplay > 0 && dd->connector) {
        if (SDLOP_DRM_drmModeSetCrtc(vid->drm_fd, dd->crtc->crtc_id, fb, 0, 0,
                                     &dd->connector->connector_id, 1,
                                     &restore) != 0) {
            /* not fatal: the console may have torn the buffer down */
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: could not restore original CRTC mode on %s", dd->name);
        }
    }
}

/* Restore everything for one display and remove it from the core display
 * list (send_event = true for hotplug removal). */
static void kmsdrm_teardown_display(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd, bool send_event)
{
    /* drop the cached atomic mode blob before the fd goes away */
    if (vid->drm_fd >= 0 && dd->atomic.mode_blob
        && SDLOP_DRM_ATOMIC_Available()) {
        SDLOP_DRM_ATOMIC_drmModeDestroyPropertyBlob(vid->drm_fd, dd->atomic.mode_blob);
    }
    memset(&dd->atomic, 0, sizeof(dd->atomic));

    /* restore the CRTC's VRR state to what it was at init (best effort) */
    if (vid->drm_fd >= 0 && dd->crtc) {
        KMSDRM_CrtcSetVrr(vid->drm_fd, dd->crtc->crtc_id, dd->saved_vrr);
        dd->vrr_enabled = false;
    }

    kmsdrm_restore_original_mode(vid, dd);

    /* if an atomic cursor plane was in use, drop its FB */
    if (dd->atomic_cursor.fb_id && SDLOP_DRM_drmModeRmFB) {
        SDLOP_DRM_drmModeRmFB(vid->drm_fd, dd->atomic_cursor.fb_id);
    }
    memset(&dd->atomic_cursor, 0, sizeof(dd->atomic_cursor));

    if (dd->cursor_bo || dd->cursor_dumb) {
        /* exactly one of the two exists: GBM bo, or the dumb buffer used when
           GBM is unavailable. Both have to go, or the cursor buffer (and its
           mapping) leaks on every quit in the GBM-free path. */
        kmsdrm_cursor_dumb_free(dd);
        if (dd->cursor_visible && dd->crtc) {
            SDLOP_DRM_drmModeSetCursor(vid->drm_fd, dd->crtc->crtc_id, 0, 0, 0);
            dd->cursor_visible = false;
        }
        if (dd->cursor_bo) {
            SDLOP_GBM_gbm_bo_destroy(dd->cursor_bo);
            dd->cursor_bo = NULL;
        }
    }
    /* Detach live windows before the connector/CRTC go away. Reusing this
     * slot for a new connector must never silently retarget a window with
     * buffers sized for the old mode. */
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        KMSDRM_WindowData *wd = (KMSDRM_WindowData *)w->driverdata;
        if (wd && wd->display == dd) {
            wd->display = NULL;
            wd->crtc_programmed = false;
            wd->egl_surface_dirty = true;
            KMSDRM_DeferEvent(w, KMSDRM_DEFER_DRAW);
        }
    }

    if (dd->connector) {
        SDLOP_DRM_drmModeFreeConnector(dd->connector);
        dd->connector = NULL;
    }
    if (dd->crtc) {
        SDLOP_DRM_drmModeFreeCrtc(dd->crtc);
        dd->crtc = NULL;
    }
    dd->connected = false;
    if (dd->display_id) {
        SDLOP_DelDisplay(dd->display_id, send_event);
        dd->display_id = 0;
    }
}

static void kmsdrm_deinit_displays(void)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    for (int i = 0; i < vid->num_displays; i++) {
        kmsdrm_teardown_display(vid, &vid->displays[i], false);
    }
    vid->num_displays = 0;

    if (vid->drm_fd >= 0) {
        close(vid->drm_fd);
        vid->drm_fd = -1;
    }
}

/* ------------------------------------------------------------------ */
/* Connector hotplug (netlink uevents)                                */
/* ------------------------------------------------------------------ */

static bool kmsdrm_display_connector_alive(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd)
{
    if (!dd->connector) {
        return false;
    }
    drmModeConnector *c = SDLOP_DRM_drmModeGetConnector(vid->drm_fd, dd->connector->connector_id);
    bool alive = c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0;
    if (c) {
        SDLOP_DRM_drmModeFreeConnector(c);
    }
    return alive;
}

static void kmsdrm_hotplug_rescan(KMSDRM_DeviceData *vid)
{
    drmModeRes *resources = SDLOP_DRM_drmModeGetResources(vid->drm_fd);
    if (!resources) {
        return;
    }

    /* 1. retire displays whose connector vanished */
    for (int i = 0; i < vid->num_displays; i++) {
        KMSDRM_DisplayData *dd = &vid->displays[i];
        if (!dd->connected) {
            continue;
        }
        bool alive = false;
        for (int j = 0; j < resources->count_connectors && !alive; j++) {
            if (resources->connectors[j] == dd->connector->connector_id) {
                alive = kmsdrm_display_connector_alive(vid, dd);
            }
        }
        if (!alive) {
            kmsdrm_log("KMSDRM: hotplug: display removed (%s)", dd->name);
            kmsdrm_teardown_display(vid, dd, true);
        }
    }

    /* 2. pick up newly connected connectors (reuse retired slots) */
    uint32_t used_crtcs[SDLOP_MAX_DISPLAYS];
    int num_used = 0;
    for (int i = 0; i < vid->num_displays; i++) {
        if (vid->displays[i].connected) {
            used_crtcs[num_used++] = vid->displays[i].crtc->crtc_id;
        }
    }
    for (int j = 0; j < resources->count_connectors; j++) {
        drmModeConnector *conn = SDLOP_DRM_drmModeGetConnector(vid->drm_fd, resources->connectors[j]);
        if (!conn || conn->connection != DRM_MODE_CONNECTED || conn->count_modes == 0) {
            if (conn) {
                SDLOP_DRM_drmModeFreeConnector(conn);
            }
            continue;
        }
        bool known = false;
        for (int i = 0; i < vid->num_displays; i++) {
            KMSDRM_DisplayData *dd = &vid->displays[i];
            if (dd->connected && dd->connector->connector_id == conn->connector_id) {
                known = true;
                break;
            }
        }
        if (known) {
            SDLOP_DRM_drmModeFreeConnector(conn);
            continue;
        }
        int slot = -1;
        for (int i = 0; i < vid->num_displays; i++) {
            if (vid->displays[i].connected) {
                continue;
            }
            /* A retired slot still referenced by a live window must not be
             * reused: its buffers were sized for the old connector's mode. */
            bool in_use = false;
            for (SDL_Window *w = sdlop.windows; w; w = w->next) {
                KMSDRM_WindowData *wd = (KMSDRM_WindowData *)w->driverdata;
                if (wd && wd->display == &vid->displays[i]) {
                    in_use = true;
                    break;
                }
            }
            if (!in_use) {
                slot = i;
                break;
            }
        }
        if (slot < 0 && vid->num_displays < SDLOP_MAX_DISPLAYS) {
            slot = vid->num_displays++;
        }
        if (slot < 0) {
            SDLOP_DRM_drmModeFreeConnector(conn);
            continue;
        }
        KMSDRM_DisplayData *dd = &vid->displays[slot];
        if (!kmsdrm_init_display_one(vid, resources, conn, used_crtcs, num_used, dd)) {
            SDLOP_DRM_drmModeFreeConnector(conn);
            continue; /* leave the slot retired */
        }
        uint32_t mhz = (uint32_t)KMSDRM_ModeRefreshMHz(&dd->mode);
        dd->display_id = SDLOP_AddDisplay(dd->name,
                                          (int)dd->mode.hdisplay, (int)dd->mode.vdisplay,
                                          (int)mhz,
                                          kmsdrm_orientation_from_degrees(dd->panel_orientation_degrees),
                                          dd, true /* hotplug: send SDL_EVENT_DISPLAY_ADDED */);
        used_crtcs[num_used++] = dd->crtc->crtc_id;
        kmsdrm_register_fullscreen_modes(dd);
        kmsdrm_publish_display_props(dd);
        kmsdrm_log("KMSDRM: hotplug: display added (%s, %dx%d)",
                   dd->name, dd->mode.hdisplay, dd->mode.vdisplay);
    }

    SDLOP_DRM_drmModeFreeResources(resources);
}

void KMSDRM_HotplugCheck(KMSDRM_DeviceData *vid)
{
    if (vid->hotplug_fd < 0 || !vid->vt_active) {
        return;
    }
    char buf[4096];
    for (int i = 0; i < 16; i++) {
        ssize_t n = recv(vid->hotplug_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
        if (n <= 0) {
            break;
        }
        buf[n] = '\0';
        if (strstr(buf, "SUBSYSTEM=drm")
            && (strstr(buf, "HOTPLUG=1") || strstr(buf, "ACTION=change")
                || strstr(buf, "ACTION=add") || strstr(buf, "ACTION=remove"))) {
            kmsdrm_hotplug_rescan(vid);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Mode selection                                                      */
/* ------------------------------------------------------------------ */

int KMSDRM_ModeRefreshMHz(const drmModeModeInfo *m)
{
    uint64_t num = (uint64_t)m->clock * 1000;
    uint64_t den = (uint64_t)m->htotal * (uint64_t)m->vtotal;
    if (m->flags & DRM_MODE_FLAG_INTERLACE) {
        num *= 2;
    }
    if (m->flags & DRM_MODE_FLAG_DBLSCAN) {
        den *= 2;
    }
    if (m->vscan > 1) {
        den *= m->vscan;
    }
    return den ? (int)(num / den) : 0;
}

/* Closest mode to w x h; NULL when the connector has no modes. */
static drmModeModeInfo *kmsdrm_closest_mode(KMSDRM_DisplayData *dd, int w, int h)
{
    drmModeConnector *conn = dd->connector;
    drmModeModeInfo *best = NULL;
    long best_cost = LONG_MAX;

    for (int i = 0; i < conn->count_modes; i++) {
        drmModeModeInfo *m = &conn->modes[i];
        long area_cost = labs((long)m->hdisplay * m->vdisplay - (long)w * h);
        long side_cost = labs(m->hdisplay - w) + labs(m->vdisplay - h);
        long cost = side_cost * 1000000 + area_cost;
        if (cost < best_cost ||
            (cost == best_cost && best && KMSDRM_ModeRefreshMHz(m) > KMSDRM_ModeRefreshMHz(best))) {
            best = m;
            best_cost = cost;
        }
    }
    return best;
}

static drmModeModeInfo *kmsdrm_preferred_mode(KMSDRM_DisplayData *dd)
{
    drmModeConnector *conn = dd->connector;
    drmModeModeInfo *best = NULL;

    for (int i = 0; i < conn->count_modes; i++) {
        drmModeModeInfo *m = &conn->modes[i];
        if (m->type & DRM_MODE_TYPE_PREFERRED) {
            return m;
        }
        if (!best || (m->hdisplay * m->vdisplay) > (best->hdisplay * best->vdisplay)) {
            best = m;
        }
    }
    return best;
}

/* Pick the mode for the window; windowed = closest to requested size,
 * fullscreen = preferred. */
static drmModeModeInfo kmsdrm_select_mode(KMSDRM_DisplayData *dd, int w, int h, bool fullscreen)
{
    drmModeModeInfo *m = fullscreen
        ? kmsdrm_preferred_mode(dd)
        : (w > 0 && h > 0 ? kmsdrm_closest_mode(dd, w, h) : NULL);
    if (!m) {
        m = kmsdrm_preferred_mode(dd);
    }
    if (!m) {
        m = &dd->mode; /* paranoia: connector reported modes at probe time */
    }
    return *m;
}

/* Pick the connector mode matching an explicitly requested exclusive
 * fullscreen mode: same dimensions, closest refresh rate (SDL3 behavior). */
static drmModeModeInfo kmsdrm_select_exclusive_mode(KMSDRM_DisplayData *dd,
                                                    const SDL_DisplayMode *want)
{
    drmModeConnector *conn = dd->connector;
    drmModeModeInfo *best = NULL;
    long best_cost = LONG_MAX;
    int want_mhz = 0;
    if (want->refresh_rate_numerator > 0 && want->refresh_rate_denominator > 0) {
        want_mhz = (int)((int64_t)want->refresh_rate_numerator * 1000 / want->refresh_rate_denominator);
    }
    for (int i = 0; conn && i < conn->count_modes; i++) {
        drmModeModeInfo *m = &conn->modes[i];
        if ((int)m->hdisplay != want->w || (int)m->vdisplay != want->h) {
            continue;
        }
        long cost = want_mhz > 0 ? labs((long)KMSDRM_ModeRefreshMHz(m) - want_mhz) : 0;
        if (!best || cost < best_cost) {
            best = m;
            best_cost = cost;
        }
    }
    if (best) {
        return *best;
    }
    /* the requested mode vanished from the connector: closest match */
    return kmsdrm_select_mode(dd, want->w, want->h, true);
}

/* Mode selection that honors an explicit exclusive fullscreen request. */
static drmModeModeInfo kmsdrm_select_mode_for_window(SDL_Window *window, KMSDRM_DisplayData *dd, bool fullscreen)
{
    if (fullscreen && window->has_fullscreen_mode && window->fullscreen_mode.w > 0) {
        return kmsdrm_select_exclusive_mode(dd, &window->fullscreen_mode);
    }
    return kmsdrm_select_mode(dd, window->w, window->h, fullscreen);
}

/* ------------------------------------------------------------------ */
/* Framebuffer helpers                                                 */
/* ------------------------------------------------------------------ */

static void KMSDRM_FBDestroyCallback(struct gbm_bo *bo, void *data)
{
    (void)bo;
    KMSDRM_FBInfo *fb_info = (KMSDRM_FBInfo *)data;
    if (fb_info) {
        if (fb_info->drm_fd >= 0 && fb_info->fb_id != 0) {
            SDLOP_DRM_drmModeRmFB(fb_info->drm_fd, fb_info->fb_id);
        }
        free(fb_info);
    }
}

KMSDRM_DeviceData *KMSDRM_GetDevice(void)
{
    return &kmsdrm;
}

void KMSDRM_DestroySwScanout(SDL_Window *window)
{
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (windata) {
        kmsdrm_destroy_dumb(&kmsdrm, windata);
    }
}

static uint32_t kmsdrm_add_fb(int fd, uint32_t w, uint32_t h, uint32_t stride,
                              uint32_t handle, uint32_t fourcc)
{
    uint32_t fb = 0;
    if (SDLOP_DRM_drmModeAddFB2) {
        uint32_t handles[4] = { handle, 0, 0, 0 };
        uint32_t pitches[4] = { stride, 0, 0, 0 };
        uint32_t offsets[4] = { 0, 0, 0, 0 };
        if (SDLOP_DRM_drmModeAddFB2(fd, w, h, fourcc, handles, pitches, offsets, &fb, 0) == 0) {
            return fb;
        }
        fb = 0;
    }
    if (SDLOP_DRM_drmModeAddFB(fd, w, h, 24, 32, stride, handle, &fb) == 0) {
        return fb;
    }
    return 0;
}

KMSDRM_FBInfo *KMSDRM_FBFromBO(int drm_fd, struct gbm_bo *bo)
{
    if (!SDLOP_GBM_Available()) {
        return NULL;
    }

    /* reuse an FB already attached to this BO */
    KMSDRM_FBInfo *fb_info = (KMSDRM_FBInfo *)SDLOP_GBM_gbm_bo_get_user_data(bo);
    if (fb_info) {
        return fb_info;
    }

    fb_info = (KMSDRM_FBInfo *)calloc(1, sizeof(KMSDRM_FBInfo));
    if (!fb_info) {
        return NULL;
    }
    fb_info->drm_fd = drm_fd;

    unsigned w = SDLOP_GBM_gbm_bo_get_width(bo);
    unsigned h = SDLOP_GBM_gbm_bo_get_height(bo);
    uint32_t format = SDLOP_GBM_gbm_bo_get_format(bo);

    int rc = -1;
    uint32_t strides[4] = { 0 }, handles[4] = { 0 }, offsets[4] = { 0 };
    uint64_t modifiers[4] = { 0 };
    int num_planes = 0;

    modifiers[0] = SDLOP_GBM_gbm_bo_get_modifier ? SDLOP_GBM_gbm_bo_get_modifier(bo) : 0;
    num_planes = SDLOP_GBM_gbm_bo_get_plane_count ? SDLOP_GBM_gbm_bo_get_plane_count(bo) : 1;
    if (num_planes < 1) {
        num_planes = 1;
    }
    if (num_planes > 4) {
        num_planes = 4;
    }
    for (int i = 0; i < num_planes; i++) {
        strides[i] = SDLOP_GBM_gbm_bo_get_stride_for_plane ? SDLOP_GBM_gbm_bo_get_stride_for_plane(bo, i) : SDLOP_GBM_gbm_bo_get_stride(bo);
        handles[i] = SDLOP_GBM_gbm_bo_get_handle_for_plane ? SDLOP_GBM_gbm_bo_get_handle_for_plane(bo, i).u32 : SDLOP_GBM_gbm_bo_get_handle(bo).u32;
        offsets[i] = SDLOP_GBM_gbm_bo_get_offset ? SDLOP_GBM_gbm_bo_get_offset(bo, i) : 0;
        modifiers[i] = modifiers[0];
    }

    uint32_t flags = 0;
    if (modifiers[0] && modifiers[0] != DRM_FORMAT_MOD_INVALID) {
        flags = DRM_MODE_FB_MODIFIERS;
    }
    if (SDLOP_DRM_drmModeAddFB2WithModifiers) {
        rc = SDLOP_DRM_drmModeAddFB2WithModifiers(drm_fd, w, h, format, handles, strides, offsets,
                                                  modifiers, &fb_info->fb_id, flags);
    }
    if (rc < 0) {
        strides[0] = SDLOP_GBM_gbm_bo_get_stride(bo);
        handles[0] = SDLOP_GBM_gbm_bo_get_handle(bo).u32;
        uint32_t offs[4] = { 0, 0, 0, 0 };
        uint32_t fmt_handles[4] = { handles[0], 0, 0, 0 };
        uint32_t fmt_pitches[4] = { strides[0], 0, 0, 0 };
        rc = -1;
        if (SDLOP_DRM_drmModeAddFB2) {
            rc = SDLOP_DRM_drmModeAddFB2(drm_fd, w, h, format, fmt_handles, fmt_pitches, offs,
                                         &fb_info->fb_id, 0);
        }
        if (rc < 0) {
            rc = SDLOP_DRM_drmModeAddFB(drm_fd, w, h, 24, 32, strides[0], handles[0], &fb_info->fb_id);
        }
    }
    if (rc < 0) {
        free(fb_info);
        return NULL;
    }

    SDLOP_GBM_gbm_bo_set_user_data(bo, fb_info, KMSDRM_FBDestroyCallback);
    return fb_info;
}

/* ------------------------------------------------------------------ */
/* Page flips                                                          */
/*                                                                     */
/* The kernel keeps the flip cookie until the event arrives. A bool in
 * the window is not enough: a late event would clear a newer flip, and
 * a timeout would leave the kernel holding a pointer to freed memory.
 * Every flip gets its own heap object, matched by the kernel cookie.  */
/* ------------------------------------------------------------------ */

static KMSDRM_Flip *kmsdrm_flip_alloc(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata)
{
    KMSDRM_DisplayData *dd = windata->display;
    if (windata->flip) {
        errno = EBUSY; /* wlroots-style guard: never queue a second flip */
        return NULL;
    }
    if (!dd || !dd->crtc) {
        errno = ENODEV;
        return NULL;
    }
    KMSDRM_Flip *flip = (KMSDRM_Flip *)calloc(1, sizeof(*flip));
    if (!flip) {
        errno = ENOMEM;
        return NULL;
    }
    flip->crtc_id = dd->crtc->crtc_id;
    flip->window = windata;
    flip->next = vid->flips;
    vid->flips = flip;
    windata->flip = flip;
    return flip;
}

static void kmsdrm_flip_unlink(KMSDRM_DeviceData *vid, KMSDRM_Flip *flip)
{
    KMSDRM_Flip **link = &vid->flips;
    while (*link) {
        if (*link == flip) {
            *link = flip->next;
            flip->next = NULL;
            return;
        }
        link = &(*link)->next;
    }
}

static void kmsdrm_flip_free(KMSDRM_DeviceData *vid, KMSDRM_Flip *flip)
{
    if (!flip) {
        return;
    }
    kmsdrm_flip_unlink(vid, flip);
    if (flip->window && flip->window->flip == flip) {
        flip->window->flip = NULL;
    }
    free(flip);
}

/* Free resources of windows that were destroyed while their flip was still
 * in flight. This runs only after the kernel has signalled the cookie. */
static void kmsdrm_flip_reap(KMSDRM_DeviceData *vid)
{
    KMSDRM_Flip **link = &vid->flips;
    while (*link) {
        KMSDRM_Flip *flip = *link;
        if (!flip->abandoned || !flip->done) {
            link = &flip->next;
            continue;
        }
        *link = flip->next;
        KMSDRM_WindowData *windata = flip->window;
        free(flip);
        if (windata) {
            KMSDRM_DestroyGLSurfaces(windata);
            kmsdrm_destroy_dumb(vid, windata);
            free(windata);
        }
    }
}

/* Free all flip cookies at shutdown: the DRM fd is about to close, so no
 * further events can arrive to reap abandoned ones. */
static void kmsdrm_flip_drain(KMSDRM_DeviceData *vid)
{
    KMSDRM_Flip *flip = vid->flips;
    while (flip) {
        KMSDRM_Flip *next = flip->next;
        KMSDRM_WindowData *windata = flip->window;
        bool abandoned = flip->abandoned;
        free(flip);
        if (windata && abandoned) {
            KMSDRM_DestroyGLSurfaces(windata);
            kmsdrm_destroy_dumb(vid, windata);
            free(windata);
        }
        flip = next;
    }
    vid->flips = NULL;
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        KMSDRM_WindowData *windata = (KMSDRM_WindowData *)w->driverdata;
        if (windata && windata->flip) {
            windata->flip = NULL;
        }
    }
}

int KMSDRM_QueueFlip(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata,
                     uint32_t fb_id, bool use_atomic, uint32_t page_flip_flags)
{
    KMSDRM_Flip *flip = kmsdrm_flip_alloc(vid, windata);
    if (!flip) {
        return -1; /* errno set by kmsdrm_flip_alloc */
    }
    int ret;
    if (use_atomic) {
        ret = KMSDRM_AtomicFlip(vid, windata->display, fb_id, flip);
    } else {
        ret = SDLOP_DRM_drmModePageFlip(vid->drm_fd, flip->crtc_id, fb_id,
                                        page_flip_flags, flip);
    }
    if (ret != 0) {
        int err = errno;
        kmsdrm_flip_free(vid, flip);
        errno = err;
    }
    return ret;
}

void KMSDRM_FlipHandler(int fd, unsigned int frame, unsigned int sec, unsigned int usec,
                        unsigned int crtc_id, void *data)
{
    (void)fd; (void)frame; (void)sec; (void)usec; (void)crtc_id;
    if (data) {
        ((KMSDRM_Flip *)data)->done = true;
    }
}

bool KMSDRM_WaitPageflip(KMSDRM_DeviceData *viddata, KMSDRM_WindowData *windata, int timeout_ms)
{
    KMSDRM_Flip *flip = windata->flip;
    if (!flip) {
        return true;
    }
    drmEventContext ev = { 0 };
    struct pollfd pfd = { 0 };
    int elapsed = 0;
    const int step_ms = 10;

    ev.version = DRM_EVENT_CONTEXT_VERSION;
    ev.page_flip_handler2 = KMSDRM_FlipHandler;

    pfd.fd = viddata->drm_fd;
    pfd.events = POLLIN;

    /* A previous wait already timed out on this flip. Do not stall every
     * subsequent frame for the full timeout: drain non-blocking and report
     * the still-pending flip. The cookie stays alive for PumpEvents/quit. */
    if (flip->timed_out && !flip->done) {
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
            SDLOP_DRM_drmHandleEvent(viddata->drm_fd, &ev);
        }
        if (!flip->done) {
            return false;
        }
    }

    while (!flip->done) {
        pfd.revents = 0;
        int ret = poll(&pfd, 1, timeout_ms < 0 ? -1 : step_ms);

        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: poll error waiting for page flip");
            return false; /* keep the cookie: the kernel may still signal it */
        }
        if (timeout_ms >= 0 && ret == 0) {
            elapsed += step_ms;
            if (elapsed >= timeout_ms) {
                if (!flip->timed_out) {
                    SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                                 "KMSDRM: page flip did not complete within %d ms; "
                                 "keeping the cookie until its event arrives", timeout_ms);
                    flip->timed_out = true;
                }
                return false;
            }
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                         "KMSDRM: DRM fd hung up or invalid (revents=0x%x) while waiting for page flip",
                         pfd.revents);
            return false;
        }
        if (pfd.revents & POLLIN) {
            SDLOP_DRM_drmHandleEvent(viddata->drm_fd, &ev);
        }
    }

    kmsdrm_flip_free(viddata, flip);
    kmsdrm_flip_reap(viddata);
    return true;
}

/* ------------------------------------------------------------------ */
/* Software (dumb buffer) scanout                                      */
/* ------------------------------------------------------------------ */

static void kmsdrm_destroy_dumb(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata)
{
    for (int i = 0; i < 2; i++) {
        if (windata->sw_map[i]) {
            munmap(windata->sw_map[i], (size_t)windata->sw_size);
            windata->sw_map[i] = NULL;
        }
        if (windata->sw_fb_id[i]) {
            SDLOP_DRM_drmModeRmFB(vid->drm_fd, windata->sw_fb_id[i]);
            windata->sw_fb_id[i] = 0;
        }
        if (windata->sw_handle[i]) {
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, windata->sw_handle[i]);
            windata->sw_handle[i] = 0;
        }
    }
    windata->sw_active = false;
    windata->sw_pitch = 0;
    windata->sw_size = 0;
    windata->sw_draw = 0;
    windata->sw_front = -1;
    windata->sw_cursor_blended = false;
}

static bool kmsdrm_create_dumb(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata, uint32_t w, uint32_t h)
{
    /* Build the new scanout in local state first. The old dumb buffers -
     * and with them the cached window surface - stay valid until every
     * step has succeeded, so a failure here leaves the window usable
     * instead of dangling the cached surface at unmapped memory. */
    uint32_t new_handle[2] = { 0, 0 }, new_fb[2] = { 0, 0 };
    void *new_map[2] = { NULL, NULL };
    int new_pitch = 0;
    uint64_t new_size = 0;

    for (int i = 0; i < 2; i++) {
        uint32_t handle = 0, pitch = 0;
        uint64_t size = 0;
        int ret = SDLOP_DRM_drmModeCreateDumbBuffer(vid->drm_fd, w, h, 32, 0, &handle, &pitch, &size);
        if (ret != 0) {
            SDL_SetError("drmModeCreateDumbBuffer(%ux%u) failed: %s", w, h, strerror(errno));
            goto failed;
        }
        if (i == 0) { /* both buffers are identical in layout */
            new_pitch = (int)pitch;
            new_size = size;
        }
        uint64_t map_offset = 0;
        if (SDLOP_DRM_drmModeMapDumbBuffer(vid->drm_fd, handle, &map_offset) != 0) {
            SDL_SetError("drmModeMapDumbBuffer failed: %s", strerror(errno));
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            goto failed;
        }
        void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, vid->drm_fd, (off_t)map_offset);
        if (p == MAP_FAILED) {
            SDL_SetError("mmap dumb buffer failed: %s", strerror(errno));
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            goto failed;
        }
        uint32_t fb = kmsdrm_add_fb(vid->drm_fd, w, h, pitch, handle, DRM_FORMAT_XRGB8888);
        if (!fb) {
            SDL_SetError("drmModeAddFB failed for dumb buffer");
            munmap(p, (size_t)size);
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            goto failed;
        }
        memset(p, 0, (size_t)size);
        new_handle[i] = handle;
        new_map[i] = p;
        new_fb[i] = fb;
    }

    /* everything is in place: drop the old scanout and adopt the new one */
    kmsdrm_destroy_dumb(vid, windata);
    for (int i = 0; i < 2; i++) {
        windata->sw_handle[i] = new_handle[i];
        windata->sw_fb_id[i] = new_fb[i];
        windata->sw_map[i] = new_map[i];
    }
    windata->sw_pitch = new_pitch;
    windata->sw_size = new_size;
    windata->sw_draw = 0;
    windata->sw_front = -1;
    windata->sw_cursor_blended = false;
    windata->sw_active = true;
    return true;

failed:
    /* destroy only the partial new scanout; the old one is untouched */
    for (int i = 0; i < 2; i++) {
        if (new_map[i]) {
            munmap(new_map[i], (size_t)new_size);
        }
        if (new_fb[i]) {
            SDLOP_DRM_drmModeRmFB(vid->drm_fd, new_fb[i]);
        }
        if (new_handle[i]) {
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, new_handle[i]);
        }
    }
    return false;
}

/* Fill both dumb buffers with a color (ARGB XRGB8888). */
static void kmsdrm_fill_sw(KMSDRM_WindowData *windata, uint32_t w, uint32_t h, uint32_t argb)
{
    for (int i = 0; i < 2; i++) {
        uint32_t *p = (uint32_t *)windata->sw_map[i];
        if (!p) {
            continue;
        }
        size_t pitch_pix = windata->sw_pitch / 4;
        for (uint32_t y = 0; y < h; y++) {
            uint32_t *row = p + (size_t)y * pitch_pix;
            for (uint32_t x = 0; x < w; x++) {
                row[x] = argb;
            }
        }
    }
}

static void kmsdrm_retarget_surface(SDL_Window *window, KMSDRM_WindowData *windata)
{
    if (!window->surface || !windata->sw_active) {
        return;
    }
    KMSDRM_DisplayData *dd = windata->display;
    window->surface->pixels = windata->sw_map[windata->sw_draw];
    window->surface->pitch = (int)windata->sw_pitch;
    if (window->surface->w != (int)dd->mode.hdisplay || window->surface->h != (int)dd->mode.vdisplay) {
        window->surface->w = (int)dd->mode.hdisplay;
        window->surface->h = (int)dd->mode.vdisplay;
        SDL_SetSurfaceClipRect(window->surface, NULL); /* the old clip may exceed the new size */
    }
}

/* Program the CRTC with the buffer the app just finished (first present,
 * after a mode change, or when page flips are unavailable/disabled). */
static bool kmsdrm_crtc_set(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata, uint32_t fb_id)
{
    KMSDRM_DisplayData *dd = windata->display;

    if (dd->atomic.available) {
        if (KMSDRM_AtomicModeset(vid, dd, fb_id)) {
            windata->crtc_programmed = true;
            windata->lost_master = false;
            return true;
        }
        int atomic_err = errno;
        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                    "KMSDRM: atomic modeset failed (%s); falling back to drmModeSetCrtc",
                    strerror(atomic_err));
        if (is_permission_error(atomic_err)) {
            windata->lost_master = true;
        } else if (atomic_err == EINVAL || atomic_err == ENOSYS) {
            /* hard rejection: this driver will not do atomic for this
             * display either; stop paying for a failing ioctl per flip */
            windata->display->atomic.available = false;
        }
        /* fall through to the legacy path */
    }

    int ret = SDLOP_DRM_drmModeSetCrtc(vid->drm_fd, dd->crtc->crtc_id, fb_id, 0, 0,
                                       &dd->connector->connector_id, 1, &dd->mode);
    if (ret != 0) {
        int err = errno;
        if (is_permission_error(err)) {
            windata->lost_master = true;
        }
        return SDL_SetError("drmModeSetCrtc failed: %s", strerror(err));
    }
    windata->crtc_programmed = true;
    windata->lost_master = false;
    return true;
}

/* Present the buffer the app drew into. Returns true on success. */
static bool kmsdrm_present_sw(KMSDRM_DeviceData *vid, SDL_Window *window)
{
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    /* Between RELDISP and the acquire signal the other VT owns the screen.
     * Presenting here would first fail with EPERM and then re-take master on
     * the next frame, putting our graphics back on the terminal's VT. */
    if (!vid->vt_active) {
        return true; /* drop the frame; the acquire handler asks for a redraw */
    }
    if (!windata->display || !windata->display->connected) {
        return SDL_SetError("KMSDRM: display disconnected (window has no live output)");
    }
    int idx = windata->sw_draw;
    uint32_t fb_id = windata->sw_fb_id[idx];

    /* KMS drivers without a cursor plane (some NVIDIA setups) reject the
     * legacy cursor ioctls. Composite the pointer into the dumb scanout so
     * offloaded Vulkan/GL still gets a visible cursor. */
    kmsdrm_blend_sw_cursor(windata);

    /* If we lost master earlier, try to get it back before programming */
    if (windata->lost_master) {
        if (!kmsdrm_ensure_master(vid)) {
            return SDL_SetError("KMSDRM: no DRM master on %s", vid->devpath);
        }
        windata->lost_master = false;
        windata->crtc_programmed = false; /* CRTC state unknown: reprogram */
    }

    /* Never reuse a buffer while the kernel can still flip to it. */
    if (windata->flip && !KMSDRM_WaitPageflip(vid, windata, flip_timeout_ms())) {
        return SDL_SetError("KMSDRM: previous page flip did not complete");
    }

    bool ok = false;
    const bool use_atomic = windata->display->atomic.available;
    if (!windata->crtc_programmed || vid->no_flip) {
        ok = kmsdrm_crtc_set(vid, windata, fb_id);
    } else {
        int ret = KMSDRM_QueueFlip(vid, windata, fb_id, use_atomic,
                                   DRM_MODE_PAGE_FLIP_EVENT);
        int err = errno;
        if (ret != 0 && err == EBUSY &&
            KMSDRM_WaitPageflip(vid, windata, flip_timeout_ms())) {
            ret = KMSDRM_QueueFlip(vid, windata, fb_id, use_atomic,
                                   DRM_MODE_PAGE_FLIP_EVENT);
            err = errno;
        }
        if (ret == 0) {
            ok = true;
        } else if (is_permission_error(err)) {
            windata->lost_master = true;
            ok = SDL_SetError("KMSDRM: flip failed: no DRM master (%s)", strerror(err));
        } else {
            /* EINVAL after a VT switch/hotplug means the CRTC state changed.
             * Recover with a full modeset; do not latch atomic off for a
             * transient failure. */
            if (!use_atomic && (err == EINVAL || err == ENOSYS)) {
                vid->no_flip = true;
            }
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                        "KMSDRM: flip failed (%s); falling back to modeset", strerror(err));
            /* A pending kernel flip must be reaped before a blocking modeset. */
            ok = windata->flip
                     ? SDL_SetError("KMSDRM: page flip still pending")
                     : kmsdrm_crtc_set(vid, windata, fb_id);
        }
    }

    /* Wait for the flip to land, then make the previously displayed buffer
     * the draw buffer. Synchronous vsync, same trade as GL swap with
     * swap interval 1. */
    if (ok && windata->flip && !KMSDRM_WaitPageflip(vid, windata, flip_timeout_ms())) {
        ok = false;
    }

    if (ok) {
        windata->sw_front = idx;
        windata->sw_draw = 1 - idx;
        windata->sw_cursor_blended = false;
        kmsdrm_retarget_surface(window, windata);
    }
    return ok;
}

bool KMSDRM_EnsureSwScanout(SDL_Window *window)
{
    KMSDRM_WindowData *windata = window ? (KMSDRM_WindowData *)window->driverdata : NULL;
    if (!windata || !windata->display) {
        return SDL_SetError("Invalid window");
    }
    if (windata->sw_active) {
        return true;
    }
    KMSDRM_DisplayData *dd = windata->display;
    if (!kmsdrm_create_dumb(&kmsdrm, windata, dd->mode.hdisplay, dd->mode.vdisplay)) {
        return false;
    }
    kmsdrm_fill_sw(windata, dd->mode.hdisplay, dd->mode.vdisplay, windata->clear_color);
    windata->crtc_programmed = false;
    return true;
}

bool KMSDRM_PresentSw(KMSDRM_DeviceData *vid, SDL_Window *window)
{
    return kmsdrm_present_sw(vid ? vid : &kmsdrm, window);
}

static void kmsdrm_destroy_surfaces(KMSDRM_DeviceData *vid, SDL_Window *window)
{
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (!windata) {
        return;
    }

    /* A timed-out flip is still scanned out: keep the buffers alive until
     * its event arrives rather than freeing memory under the kernel. */
    if (windata->flip && !KMSDRM_WaitPageflip(vid, windata, 500)) {
        windata->egl_surface_dirty = true;
        windata->crtc_programmed = false;
        return;
    }

    /* GL side */
    if (windata->gs || windata->gl_offload_active) {
        KMSDRM_DestroyGLSurfaces(windata);
    }

    /* software side */
    kmsdrm_destroy_dumb(vid, windata);

    /* the CRTC keeps showing whatever FB it had; if nothing restores it the
     * next window/present will reprogram it. */
    windata->crtc_programmed = false;
    windata->sw_front = -1;
    windata->sw_cursor_blended = false;
}
void KMSDRM_DestroySurfaces(KMSDRM_DeviceData *vid, SDL_Window *window)
{
    kmsdrm_destroy_surfaces(vid, window);
}

/* Recreate scanout buffers for `mode` (a not-yet-committed mode change). */
bool KMSDRM_RecreateScanout(SDLop_VideoDevice *device, SDL_Window *window,
                            const drmModeModeInfo *mode)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (!windata->display || !windata->display->connected) {
        return SDL_SetError("KMSDRM: display disconnected (window has no live output)");
    }

    if (windata->flip && !KMSDRM_WaitPageflip(vid, windata, 500)) {
        return SDL_SetError("KMSDRM: cannot change mode while a page flip is pending");
    }

    uint32_t w = mode->hdisplay, h = mode->vdisplay;

    if (windata->gl_active) {
        if (windata->gl_offload_active) {
            if (windata->gl_offload_prime) {
                void *saved_ctx = windata->gl_offload_ctx;
                KMSDRM_DestroyGLSurfaces(windata);
                windata->gl_active = true;
                windata->gl_offload_active = true;
                windata->gl_offload_prime = true;
                windata->gl_offload_ctx = saved_ctx;
                windata->egl_surface_dirty = true;
                KMSDRM_DeferEvent(window, KMSDRM_DEFER_SIZE);
                return true;
            }
            if (!kmsdrm_create_dumb(vid, windata, w, h)) {
                return false;
            }
            windata->crtc_programmed = false;
            if (windata->gl_offload_surface && windata->gl_offload_ctx) {
                if (!SDLOP_GLOffload_ResizeSurface(
                        (SDLOP_GLOffloadContext *)windata->gl_offload_ctx,
                        (SDLOP_GLOffloadSurface **)&windata->gl_offload_surface,
                        (int)w, (int)h)) {
                    return false;
                }
                windata->egl_surface_dirty = false;
            } else {
                windata->egl_surface_dirty = true;
            }
            KMSDRM_DeferEvent(window, KMSDRM_DEFER_SIZE);
            return true;
        }
        /* mode-sized GBM/EGL scanout is stale; drop it and let the GL
         * swap path recreate it at the new size */
        KMSDRM_DestroyGLSurfaces(windata);
        windata->gl_active = true;
        return true;
    }

    if (!kmsdrm_create_dumb(vid, windata, w, h)) {
        return false;
    }
    windata->crtc_programmed = false;

    /* resize the cached software surface to the new mode */
    if (window->surface) {
        SDL_Surface *old = window->surface;
        SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_XRGB8888,
                                               windata->sw_map[windata->sw_draw],
                                               (int)windata->sw_pitch);
        if (s) {
            window->surface = s;
            SDL_DestroySurface(old);
        } else {
            /* the old surface wraps the old dumb buffers, which are gone
             * now; drop it instead of leaving a pointer at unmapped memory
             * (SDL_GetWindowSurface recreates from the current buffers) */
            SDL_DestroySurface(old);
            window->surface = NULL;
            return SDL_SetError("KMSDRM: failed to rebuild the window surface");
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Hardware cursor (via GBM; unavailable -> cursor hidden, mouse fine) */
/* ------------------------------------------------------------------ */

static bool kmsdrm_ensure_gbm(void)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    if (vid->gbm_init && vid->gbm_dev) {
        return true;
    }
    if (!SDLOP_GBM_LoadSymbols()) {
        return false; /* software path still works; no cursor */
    }
    /* GBM device creation is harmless without master, but never re-take
     * master just to allocate a cursor while another VT is active. */
    if (vid->vt_active) {
        kmsdrm_ensure_master(vid);
    }
    vid->gbm_dev = SDLOP_GBM_gbm_create_device(vid->drm_fd);
    if (!vid->gbm_dev) {
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: gbm_create_device failed");
        return false;
    }
    vid->gbm_init = true;
    return true;
}

void KMSDRM_XCursorQuit(void)
{
    sdlop_cursor_theme_quit();
}

static void kmsdrm_cursor_state_reset(void);

/* SDL cursor image for the hardware cursor (premultiplied ARGB8888,
 * packed rows). kmsdrm_current_cursor NULL = default arrow. */
typedef struct KMSDRM_Cursor
{
    uint32_t *pixels;
    int w, h, hot_x, hot_y;
} KMSDRM_Cursor;

static KMSDRM_Cursor *kmsdrm_current_cursor = NULL;
static bool kmsdrm_cursor_hidden = false; /* SDL_HideCursor() */

static void kmsdrm_cursor_state_reset(void)
{
    kmsdrm_current_cursor = NULL; /* owned by its SDL_Cursor */
    kmsdrm_cursor_hidden = false;
}

static void kmsdrm_cursor_dumb_free(KMSDRM_DisplayData *dd)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    free(dd->cursor_shadow);
    dd->cursor_shadow = NULL;
    dd->cursor_shadow_size = 0;
    if (dd->cursor_map) {
        munmap(dd->cursor_map, dd->cursor_dumb_size);
        dd->cursor_map = NULL;
    }
    if (dd->cursor_dumb && SDLOP_DRM_drmModeDestroyDumbBuffer) {
        SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, dd->cursor_dumb);
    }
    dd->cursor_dumb = 0;
    dd->cursor_dumb_size = 0;
}
/* fill the cursor bo of a display with the current SDL cursor. The shared
 * bitmap helper gives KMSDRM and fbdev the same theme image and alpha. */
static bool kmsdrm_fill_cursor_bo(KMSDRM_DisplayData *dd)
{
    const uint64_t cw = dd->cursor_w, ch = dd->cursor_h;
    if (cw == 0 || ch == 0 || cw > SIZE_MAX / ch / sizeof(uint32_t)) {
        return false;
    }
    const size_t bytes = (size_t)cw * ch * sizeof(uint32_t);
    uint32_t *buf = calloc((size_t)cw * ch, sizeof(uint32_t));
    if (!buf) {
        return false;
    }
    int32_t hot_x = 0, hot_y = 0;
    const KMSDRM_Cursor *cur = kmsdrm_current_cursor;
    const struct sdlop_cursor_bitmap *bitmap = NULL;
    if (cur) {
        if (!cur->pixels || cur->w <= 0 || cur->h <= 0) {
            free(buf);
            return false;
        }
        /* larger images are clipped to the hardware cursor size (stock
         * SDL3 rejects them; a clipped cursor beats none) */
        const int w = cur->w < (int)cw ? cur->w : (int)cw;
        const int h = cur->h < (int)ch ? cur->h : (int)ch;
        for (int y = 0; y < h; y++) {
            memcpy(buf + (size_t)y * cw, cur->pixels + (size_t)y * cur->w, (size_t)w * 4);
        }
        hot_x = SDL_clamp(cur->hot_x, 0, w - 1);
        hot_y = SDL_clamp(cur->hot_y, 0, h - 1);
    } else {
        bitmap = sdlop_system_cursor_bitmap_fit(SDL_SYSTEM_CURSOR_DEFAULT, (int)cw, (int)ch);
        if (bitmap && bitmap->w > 0 && bitmap->h > 0) {
            /* The shared bitmap normally fits the plane, but clip it too so a
             * tiny cursor cap cannot overflow the buffer. */
            const int w = bitmap->w < (int)cw ? bitmap->w : (int)cw;
            const int h = bitmap->h < (int)ch ? bitmap->h : (int)ch;
            for (int y = 0; y < h; y++) {
                memcpy(buf + (size_t)y * cw,
                       bitmap->pixels + (size_t)y * bitmap->w, (size_t)w * 4);
            }
            hot_x = SDL_clamp(bitmap->hot_x, 0, w - 1);
            hot_y = SDL_clamp(bitmap->hot_y, 0, h - 1);
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                         "KMSDRM: using shared cursor bitmap (%ux%u, hot %+d,%+d)",
                         bitmap->w, bitmap->h, hot_x, hot_y);
        }
    }

    bool ok = false;
    if (dd->cursor_bo) {
        ok = SDLOP_GBM_gbm_bo_write(dd->cursor_bo, buf, bytes) == 0;
    } else if (dd->cursor_map) {
        memcpy(dd->cursor_map, buf, bytes);
        const uint32_t *px = (const uint32_t *)dd->cursor_map;
        bool any = false;
        for (size_t i = 0; i < (size_t)cw * ch && !any; i++) {
            any = (px[i] & 0xFF000000u) != 0;
        }
        if (!any) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: cursor image is fully transparent");
        }
        ok = true;
    }

    /* Keep a CPU copy for drivers with no cursor plane: the dumb-buffer
     * present path composites it into the scanout when the plane is absent. */
    if (ok && dd->cursor_shadow_size != bytes) {
        free(dd->cursor_shadow);
        dd->cursor_shadow = malloc(bytes);
        dd->cursor_shadow_size = dd->cursor_shadow ? bytes : 0;
    }
    if (ok && dd->cursor_shadow) {
        memcpy(dd->cursor_shadow, buf, bytes);
    }
    free(buf);
    if (!ok) {
        return false;
    }
    dd->cursor_hot_x = hot_x;
    dd->cursor_hot_y = hot_y;
    return true;
}

/* Composite the cursor into the dumb scanout when the driver has no usable
 * cursor plane. The shadow image is premultiplied ARGB8888, like the cursor
 * BO, so blending is a single over operation. */
static void kmsdrm_blend_sw_cursor(KMSDRM_WindowData *windata)
{
    if (windata->sw_cursor_blended || !windata->sw_active || !windata->sw_map[windata->sw_draw]) {
        return;
    }
    KMSDRM_DisplayData *dd = windata->display;
    if (!dd || dd->cursor_visible || !dd->cursor_shadow || kmsdrm_cursor_hidden) {
        return;
    }
    SDL_Window *focus = sdlop.mouse_focus;
    if (!focus || (KMSDRM_WindowData *)focus->driverdata != windata) {
        return;
    }

    const int cw = (int)dd->cursor_w, ch = (int)dd->cursor_h;
    const int x0 = (int)sdlop.mouse_x - dd->cursor_hot_x;
    const int y0 = (int)sdlop.mouse_y - dd->cursor_hot_y;
    const int dst_w = (int)dd->mode.hdisplay, dst_h = (int)dd->mode.vdisplay;
    const int sx0 = x0 < 0 ? -x0 : 0;
    const int sy0 = y0 < 0 ? -y0 : 0;
    const int sx1 = x0 + cw < dst_w ? cw : dst_w - x0;
    const int sy1 = y0 + ch < dst_h ? ch : dst_h - y0;
    if (sx0 >= sx1 || sy0 >= sy1) {
        windata->sw_cursor_blended = true;
        return;
    }

    const size_t pitch_px = (size_t)windata->sw_pitch / 4;
    uint32_t *dst = (uint32_t *)windata->sw_map[windata->sw_draw];
    for (int y = sy0; y < sy1; y++) {
        uint32_t *row = dst + (size_t)(y0 + y) * pitch_px + (size_t)x0;
        const uint32_t *src = dd->cursor_shadow + (size_t)y * (size_t)cw;
        for (int x = sx0; x < sx1; x++) {
            uint32_t s = src[x];
            uint32_t a = s >> 24;
            if (!a) {
                continue;
            }
            uint32_t d = row[x];
            if (a == 255) {
                row[x] = s;
                continue;
            }
            uint32_t inv = 255u - a;
            uint32_t r = ((d >> 16) & 0xffu) * inv / 255u + ((s >> 16) & 0xffu);
            uint32_t g = ((d >> 8) & 0xffu) * inv / 255u + ((s >> 8) & 0xffu);
            uint32_t b = (d & 0xffu) * inv / 255u + (s & 0xffu);
            row[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: software cursor composited into dumb scanout");
    windata->sw_cursor_blended = true;
}

static bool kmsdrm_ensure_cursor_bo(KMSDRM_DisplayData *dd)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    if (dd->cursor_bo || dd->cursor_dumb) {
        return true;
    }
    uint64_t cw = 0, ch = 0;
    if (SDLOP_DRM_drmGetCap(vid->drm_fd, DRM_CAP_CURSOR_WIDTH, &cw) != 0 || cw == 0 || cw > 256) {
        cw = 64;
    }
    if (SDLOP_DRM_drmGetCap(vid->drm_fd, DRM_CAP_CURSOR_HEIGHT, &ch) != 0 || ch == 0 || ch > 256) {
        ch = 64;
    }

    bool have_buffer = false;
    if (kmsdrm_ensure_gbm() &&
        SDLOP_GBM_gbm_device_is_format_supported(vid->gbm_dev, GBM_FORMAT_ARGB8888,
                                                 GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE)) {
        struct gbm_bo *bo = SDLOP_GBM_gbm_bo_create(vid->gbm_dev, (uint32_t)cw, (uint32_t)ch,
                                                    GBM_FORMAT_ARGB8888,
                                                    GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE | GBM_BO_USE_LINEAR);
        if (bo) {
            dd->cursor_bo = bo;
            have_buffer = true;
        }
    }
    if (!have_buffer) {
        /* no GBM (no Mesa, no gbm_create_device): a dumb buffer works just as
           well for drmModeSetCursor2 and needs nothing but libdrm */
        uint32_t handle = 0, pitch = 0;
        uint64_t size = 0;
        if (!SDLOP_DRM_drmModeCreateDumbBuffer ||
            SDLOP_DRM_drmModeCreateDumbBuffer(vid->drm_fd, (uint32_t)cw, (uint32_t)ch, 32, 0,
                                              &handle, &pitch, &size) != 0 ||
            !SDLOP_DRM_drmModeMapDumbBuffer) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                         "KMSDRM: no cursor buffer (GBM unavailable and no dumb buffer): %s",
                         strerror(errno));
            return false;
        }
        uint64_t offset = 0;
        if (SDLOP_DRM_drmModeMapDumbBuffer(vid->drm_fd, handle, &offset) != 0) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: cursor dumb map failed: %s", strerror(errno));
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            return false;
        }
        void *map = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, vid->drm_fd,
                         (off_t)offset);
        if (map == MAP_FAILED) {
            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: cursor dumb mmap failed: %s", strerror(errno));
            SDLOP_DRM_drmModeDestroyDumbBuffer(vid->drm_fd, handle);
            return false;
        }
        dd->cursor_dumb = handle;
        dd->cursor_dumb_size = (uint32_t)size;
        dd->cursor_map = (uint8_t *)map;
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                     "KMSDRM: hardware cursor from a dumb buffer (%ux%u, GBM unavailable)",
                     (unsigned)cw, (unsigned)ch);
    }
    dd->cursor_w = cw;
    dd->cursor_h = ch;
    dd->cursor_visible = false;
    if (!kmsdrm_fill_cursor_bo(dd)) {
        if (dd->cursor_bo) {
            SDLOP_GBM_gbm_bo_destroy(dd->cursor_bo);
            dd->cursor_bo = NULL;
        }
        kmsdrm_cursor_dumb_free(dd);
        return false;
    }
    return true;
}

static void kmsdrm_show_cursor(KMSDRM_DisplayData *dd)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    /* A cursor plane ioctl is a DRM commit too: don't put our sprite over
     * the console while switched away. */
    if (!vid->vt_active) {
        return;
    }
    if (dd->cursor_visible || kmsdrm_cursor_hidden) {
        return;
    }
    if (!dd->connected) {
        return;
    }
    if (!kmsdrm_ensure_cursor_bo(dd)) {
        return;
    }
    if (KMSDRM_AtomicCursorAvailable(vid, dd)) {
        if (KMSDRM_AtomicCursorShow(vid, dd, (int32_t)(dd->cursor_hot_x),
                                    (int32_t)(dd->cursor_hot_y))) {
            dd->cursor_visible = true;
            return;
        }
        /* fall through to the legacy ioctls */
    }
    uint32_t handle = dd->cursor_bo ? SDLOP_GBM_gbm_bo_get_handle(dd->cursor_bo).u32 : dd->cursor_dumb;
    int ret = SDLOP_DRM_drmModeSetCursor2(vid->drm_fd, dd->crtc->crtc_id, handle,
                                          (uint32_t)dd->cursor_w, (uint32_t)dd->cursor_h,
                                          dd->cursor_hot_x, dd->cursor_hot_y);
    if (ret != 0) {
        /* SetCursor2 unsupported: try the legacy path */
        ret = SDLOP_DRM_drmModeSetCursor(vid->drm_fd, dd->crtc->crtc_id, handle,
                                         (uint32_t)dd->cursor_w, (uint32_t)dd->cursor_h);
    }
    dd->cursor_visible = (ret == 0);
    if (ret != 0) {
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: hardware cursor unavailable: %s", strerror(errno));
    } else {
        SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO, "KMSDRM: hardware cursor on crtc %u (%ux%u)",
                     dd->crtc->crtc_id, (unsigned)dd->cursor_w, (unsigned)dd->cursor_h);
    }
}

static void kmsdrm_hide_cursor(KMSDRM_DisplayData *dd)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    if (!dd->cursor_visible) {
        return;
    }
    if (dd->atomic_cursor.plane_id) {
        if (KMSDRM_AtomicCursorHide(vid, dd)) {
            dd->cursor_visible = false;
            return;
        }
        /* fall through to the legacy ioctl */
    }
    if (dd->crtc) {
        SDLOP_DRM_drmModeSetCursor(vid->drm_fd, dd->crtc->crtc_id, 0, 0, 0);
    }
    dd->cursor_visible = false;
}

static void kmsdrm_move_cursor(KMSDRM_DisplayData *dd, float x, float y)
{
    KMSDRM_DeviceData *vid = &kmsdrm;

    if (!vid->vt_active || !dd->cursor_visible) {
        return;
    }
    int ix = (int)(x - (float)dd->cursor_hot_x), iy = (int)(y - (float)dd->cursor_hot_y);
    if (ix < 0) ix = 0;
    if (iy < 0) iy = 0;
    if (ix > (int)dd->mode.hdisplay - 1) ix = (int)dd->mode.hdisplay - 1;
    if (iy > (int)dd->mode.vdisplay - 1) iy = (int)dd->mode.vdisplay - 1;
    if (dd->atomic_cursor.plane_id) {
        KMSDRM_AtomicCursorShow(vid, dd, (int32_t)x, (int32_t)y);
        return;
    }
    SDLOP_DRM_drmModeMoveCursor(vid->drm_fd, dd->crtc->crtc_id, ix, iy);
}

/* ------------------------------------------------------------------ */
/* SDL cursors on the hardware cursor plane                            */
/* ------------------------------------------------------------------ */

static bool kmsdrm_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    KMSDRM_Cursor *kc = (KMSDRM_Cursor *)calloc(1, sizeof(*kc));
    if (!kc) {
        return SDL_OutOfMemory();
    }
    if (cursor->surface) {
        /* cursor planes blend premultiplied, and fbdev uses the same helper
         * for the same image, so both console drivers render identically */
        struct sdlop_cursor_bitmap bm;
        uint32_t *owned = NULL;
        if (!sdlop_cursor_bitmap_from_surface(cursor->surface, cursor->hot_x, cursor->hot_y,
                                              &bm, &owned)) {
            free(kc);
            return false;
        }
        kc->pixels = owned;
        kc->w = bm.w;
        kc->h = bm.h;
        kc->hot_x = bm.hot_x;
        kc->hot_y = bm.hot_y;
    } else {
        /* system cursor: the shared theme bitmap keeps KMSDRM and fbdev
         * visually identical, including hotspot and premultiplied alpha */
        const struct sdlop_cursor_bitmap *bm =
            sdlop_system_cursor_bitmap_fit(cursor->system_id, 0, 0);
        if (bm) {
            const size_t n = (size_t)bm->w * (size_t)bm->h;
            kc->pixels = (uint32_t *)SDL_malloc(n * 4);
            if (!kc->pixels) {
                free(kc);
                return SDL_OutOfMemory();
            }
            memcpy(kc->pixels, bm->pixels, n * 4);
            kc->w = bm->w;
            kc->h = bm->h;
            kc->hot_x = bm->hot_x;
            kc->hot_y = bm->hot_y;
        }
    }
    cursor->internal = kc;
    return true;
}

/* re-upload the current image to every display's cursor plane */
static void kmsdrm_refresh_cursors(void)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    for (int i = 0; i < vid->num_displays; ++i) {
        KMSDRM_DisplayData *dd = &vid->displays[i];
        if (!dd->cursor_bo && !dd->cursor_dumb) {
            continue;
        }
        const bool was_visible = dd->cursor_visible;
        if (was_visible) {
            kmsdrm_hide_cursor(dd);
        }
        kmsdrm_fill_cursor_bo(dd);
        if (was_visible || (!kmsdrm_cursor_hidden && dd->connected && sdlop.mouse_focus &&
                            !sdlop.relative_mode_window)) {
            kmsdrm_show_cursor(dd);
            kmsdrm_move_cursor(dd, sdlop.mouse_x, sdlop.mouse_y);
        }
    }
}

static void kmsdrm_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    KMSDRM_Cursor *kc = (KMSDRM_Cursor *)cursor->internal;
    if (kc) {
        if (kmsdrm_current_cursor == kc) {
            kmsdrm_current_cursor = NULL;
            kmsdrm_refresh_cursors();
        }
        SDL_free(kc->pixels);
        free(kc);
        cursor->internal = NULL;
    }
}

static bool kmsdrm_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;
    if (!cursor) {
        kmsdrm_cursor_hidden = true;
        for (int i = 0; i < vid->num_displays; ++i) {
            kmsdrm_hide_cursor(&vid->displays[i]);
        }
        return true;
    }
    KMSDRM_Cursor *kc = (KMSDRM_Cursor *)cursor->internal;
    KMSDRM_Cursor *want = (kc && kc->pixels) ? kc : NULL;
    const bool changed = want != kmsdrm_current_cursor;
    kmsdrm_current_cursor = want;
    kmsdrm_cursor_hidden = false;
    if (changed) {
        kmsdrm_refresh_cursors();
    } else if (!sdlop.relative_mode_window) {
        SDL_Window *focus = sdlop.mouse_focus;
        KMSDRM_WindowData *windata = focus ? (KMSDRM_WindowData *)focus->driverdata : NULL;
        if (windata && windata->display) {
            kmsdrm_show_cursor(windata->display);
            kmsdrm_move_cursor(windata->display, sdlop.mouse_x, sdlop.mouse_y);
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Window lifecycle                                                    */
/* ------------------------------------------------------------------ */

static bool kmsdrm_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;
    /* Pick the first live display; slot 0 may be retired after a hotplug. */
    KMSDRM_DisplayData *dd = NULL;
    for (int i = 0; i < vid->num_displays; i++) {
        if (vid->displays[i].connected) {
            dd = &vid->displays[i];
            break;
        }
    }
    if (!dd) {
        return SDL_SetError("KMSDRM: no connected displays");
    }

    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)calloc(1, sizeof(*windata));
    if (!windata) {
        return SDL_OutOfMemory();
    }
    windata->display = dd;
    windata->sw_draw = 0;
    windata->sw_front = -1;
    windata->sw_cursor_blended = false;
    windata->egl_surface = EGL_NO_SURFACE;
    windata->clear_color = ((uint32_t)window->clear_r << 16) | ((uint32_t)window->clear_g << 8) | window->clear_b;

    /* Vulkan windows get their scanout from VK_KHR_display instead of the
     * dumb/GBM paths; leave the CRTC alone and keep the requested size */
    if (window->flags & SDL_WINDOW_VULKAN) {
        {
            SDL_Rect vb;
            if (SDLOP_GetDisplayBoundsById(dd->display_id, &vb)) {
                window->x = vb.x;
                window->y = vb.y;
            }
        }
        window->driverdata = windata;
        sdlop.keyboard_focus = window;
        sdlop.mouse_focus = window;
        window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
        kmsdrm_log("KMSDRM: Vulkan window (scanout handled by VK_KHR_display)");

        /* The cursor plane is independent of the Vulkan scanout. Set it up
         * while DRM master is still ours: native VK_KHR_display may use the
         * primary plane itself, and offloaded Vulkan presents through our dumb
         * buffers but still needs this plane for the pointer. Showing before
         * moving also makes the first move actually take effect. */
        if (kmsdrm_ensure_cursor_bo(dd)) {
            kmsdrm_show_cursor(dd);
            kmsdrm_move_cursor(dd, (float)window->w / 2.0f, (float)window->h / 2.0f);
        }

        /* VK_KHR_display takes master itself. Handing it back here - rather
         * than at init - leaves non-Vulkan windows with master they never lost,
         * and keeps the window usable if no Vulkan surface is ever created.
         * SDLOP_KMSDRM_KEEP_MASTER=1 keeps it for us instead. */
        if (!kmsdrm_keep_master()) {
            if (SDLOP_DRM_drmDropMaster && SDLOP_DRM_drmDropMaster(vid->drm_fd) == 0) {
                kmsdrm_log("KMSDRM: DRM master handed over for the Vulkan window");
            } else {
                kmsdrm_log("KMSDRM: could not hand DRM master to the Vulkan window");
            }
        }
        return true;
    }

    /* Re-acquire master after a Vulkan-window handover or VT release for
     * the dumb/GBM scanout paths. Best effort - modesetting fails cleanly
     * later with a lost-master error if we cannot get it. */
    if (!kmsdrm_ensure_master(vid)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                    "KMSDRM: cannot re-acquire DRM master on %s; modesetting will fail",
                    vid->devpath);
    }

    /* pick the mode (windowed = closest requested, fullscreen = preferred) */
    bool fullscreen = (window->flags & SDL_WINDOW_FULLSCREEN) != 0;
    drmModeModeInfo chosen = kmsdrm_select_mode_for_window(window, dd, fullscreen);
    dd->mode = chosen;

    /* KMS windows always fill their mode; snap to the display's bounds */
    window->w = (int)dd->mode.hdisplay;
    window->h = (int)dd->mode.vdisplay;
    {
        SDL_Rect bounds;
        if (SDLOP_GetDisplayBoundsById(dd->display_id, &bounds)) {
            window->x = bounds.x;
            window->y = bounds.y;
        } else {
            window->x = 0;
            window->y = 0;
        }
    }

    if (!kmsdrm_create_dumb(vid, windata, dd->mode.hdisplay, dd->mode.vdisplay)) {
        free(windata);
        return false; /* error set by kmsdrm_create_dumb */
    }

    /* paint both buffers with the clear color so the first frame is sane */
    kmsdrm_fill_sw(windata, dd->mode.hdisplay, dd->mode.vdisplay, windata->clear_color);

    /* hardware cursor (best effort; needs GBM). Show first: move_cursor is a
     * no-op until the plane has a framebuffer. */
    if (kmsdrm_ensure_cursor_bo(dd)) {
        kmsdrm_show_cursor(dd);
        kmsdrm_move_cursor(dd, (float)window->w / 2.0f, (float)window->h / 2.0f);
    }

    window->driverdata = windata;

    /* KMS owns the screen: the window has input focus */
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;

    return true;
}

static void kmsdrm_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (!windata) {
        return;
    }
    (void)vid;

    if (windata->flip && !KMSDRM_WaitPageflip(vid, windata, 500)) {
        /* The kernel still holds windata->flip's cookie. Keep the window data
         * (and its scanout buffers) alive; kmsdrm_flip_reap() frees all of it
         * when the event finally arrives. A late event can never write into
         * freed memory this way. */
        if (windata->display && windata->display->cursor_visible) {
            kmsdrm_hide_cursor(windata->display);
        }
        windata->flip->abandoned = true;
        windata->flip = NULL;
        window->driverdata = NULL;
        return;
    }
    if (windata->display && windata->display->cursor_visible) {
        kmsdrm_hide_cursor(windata->display);
    }

    /* destroy GL scanout (if any) */
    KMSDRM_DestroyGLSurfaces(windata);

    /* destroy software scanout */
    kmsdrm_destroy_dumb(vid, windata);

    window->driverdata = NULL;
    free(windata);
}

/* present the clear-color frame if nothing has been shown yet */
static void kmsdrm_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;

    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;

    if (!windata) {
        return;
    }
    if ((window->flags & SDL_WINDOW_VULKAN) || windata->gl_active) {
        return; /* Vulkan/GL owns presentation */
    }
    if (!windata->crtc_programmed) {
        kmsdrm_present_sw(vid, window);
    }
    if (windata->display) {
        kmsdrm_show_cursor(windata->display);
    }
}

static void kmsdrm_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags &= ~(SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS);
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
}

static bool kmsdrm_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true; /* no window chrome on KMS */
}

/* Reposition a window. On KMS a window "lives" on exactly one display;
 * positioning the window's center on a different display moves scanout to
 * that display (the window is snapped to the display's bounds and sized
 * to its mode, like every KMS window). */
static bool kmsdrm_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    KMSDRM_DeviceData *vid = &kmsdrm;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (!windata || !windata->display) {
        return true; /* window was created before any display? */
    }

    /* which display does the requested position land on? use the same
     * largest-overlap rule as SDL_GetDisplayForWindow (point sampling fails
     * when the window center lands exactly on a display boundary) */
    SDL_Rect want = { window->x, window->y, window->w, window->h };
    SDL_DisplayID target_id = SDL_GetDisplayForRect(&want);
    /* Map by display id, not core display index: hotplug removal can make
     * the two lists diverge. */
    int target_index = -1;
    for (int i = 0; i < vid->num_displays; i++) {
        if (vid->displays[i].display_id == target_id) {
            target_index = i;
            break;
        }
    }
    if (vid->num_displays == 0) {
        return SDL_SetError("KMSDRM: no displays");
    }
    if (target_index < 0) {
        target_index = 0;
    }

    KMSDRM_DisplayData *old_dd = windata->display;
    KMSDRM_DisplayData *new_dd = &vid->displays[target_index];

    if (new_dd == old_dd || !new_dd->connected) {
        /* snap to the display bounds (KMS windows always fill their mode) */
        SDL_Rect bounds;
        if (SDLOP_GetDisplayBoundsById(old_dd->display_id, &bounds)) {
            window->x = bounds.x;
            window->y = bounds.y;
        }
        return true;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO,
                "KMSDRM: moving window to display %d (%s)", target_index, new_dd->name);

    /* the cursor follows the window; hide it on the old display */
    if (old_dd->cursor_visible) {
        kmsdrm_hide_cursor(old_dd);
    }

    /* if this window is the last one on the old display, restore its
     * original CRTC to the initial (console) configuration */
    int windows_on_old = 0;
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        KMSDRM_WindowData *wd = (KMSDRM_WindowData *)w->driverdata;
        if (wd && wd->display == old_dd) {
            windows_on_old++;
        }
    }
    if (windows_on_old <= 1 && !(window->flags & SDL_WINDOW_VULKAN)) {
        kmsdrm_restore_original_mode(vid, old_dd);
    }

    windata->display = new_dd;
    windata->crtc_programmed = false;

    /* pick the mode for the new display and rebuild scanout */
    bool fullscreen = (window->flags & SDL_WINDOW_FULLSCREEN) != 0;
    drmModeModeInfo chosen = kmsdrm_select_mode_for_window(window, new_dd, fullscreen);
    if (!KMSDRM_RecreateScanout(device, window, &chosen)) {
        /* roll back to the old display (buffers are display-agnostic) */
        windata->display = old_dd;
        windata->crtc_programmed = false;
        window->w = (int)old_dd->mode.hdisplay;
        window->h = (int)old_dd->mode.vdisplay;
        SDL_Rect bounds;
        if (SDLOP_GetDisplayBoundsById(old_dd->display_id, &bounds)) {
            window->x = bounds.x;
            window->y = bounds.y;
        }
        if (old_dd->cursor_bo) {
            kmsdrm_move_cursor(old_dd, window->w / 2.0f, window->h / 2.0f);
            kmsdrm_show_cursor(old_dd);
        }
        return false;
    }
    new_dd->mode = chosen;
    window->w = (int)chosen.hdisplay;
    window->h = (int)chosen.vdisplay;

    SDL_Rect nb;
    if (SDLOP_GetDisplayBoundsById(new_dd->display_id, &nb)) {
        window->x = nb.x;
        window->y = nb.y;
    } else {
        window->x = 0;
        window->y = 0;
    }

    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, window->x, window->y);
    KMSDRM_DeferEvent(window, KMSDRM_DEFER_SIZE);

    /* put the cursor on the new display */
    if (!(window->flags & SDL_WINDOW_VULKAN)) {
        if (kmsdrm_ensure_cursor_bo(new_dd)) {
            kmsdrm_move_cursor(new_dd, window->w / 2.0f, window->h / 2.0f);
            kmsdrm_show_cursor(new_dd);
        }
    }
    return true;
}

static bool kmsdrm_mode_change(SDLop_VideoDevice *device, SDL_Window *window)
{
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    KMSDRM_DisplayData *dd = windata ? windata->display : NULL;
    if (!dd || !dd->connected) {
        return SDL_SetError("KMSDRM: display disconnected (window has no live output)");
    }

    /* Vulkan windows: the display mode is negotiated with the Vulkan driver
     * when the VK_KHR_display surface is created; don't modeset here */
    if (window->flags & SDL_WINDOW_VULKAN) {
        return true;
    }

    bool fullscreen = (window->flags & SDL_WINDOW_FULLSCREEN) != 0;
    drmModeModeInfo chosen = kmsdrm_select_mode_for_window(window, dd, fullscreen);

    bool changed = chosen.hdisplay != dd->mode.hdisplay ||
                   chosen.vdisplay != dd->mode.vdisplay ||
                   chosen.clock != dd->mode.clock ||
                   chosen.htotal != dd->mode.htotal ||
                   chosen.vtotal != dd->mode.vtotal;

    if (!changed) {
        /* SDL updates window->w/h with the *requested* size before the
         * backend runs; report the actual mode dimensions instead so the
         * window stays consistent with the scanout surface */
        window->w = (int)dd->mode.hdisplay;
        window->h = (int)dd->mode.vdisplay;
        return true;
    }

    /* Stage the new mode: recreate the scanout against `chosen` first and
     * commit dd->mode (plus the window dims + resize events) only after
     * the rebuild succeeded. On failure the previous mode, the retained
     * old buffers and the (non-NULL) cached surface all stay consistent. */
    if (!KMSDRM_RecreateScanout(device, window, &chosen)) {
        /* report the actual (unchanged) mode, not the requested size */
        window->w = (int)dd->mode.hdisplay;
        window->h = (int)dd->mode.vdisplay;
        return false;
    }
    dd->mode = chosen;

    window->w = (int)dd->mode.hdisplay;
    window->h = (int)dd->mode.vdisplay;

    KMSDRM_DeferEvent(window, KMSDRM_DEFER_SIZE);
    return true;
}

static bool kmsdrm_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    return kmsdrm_mode_change(device, window);
}

static bool kmsdrm_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    bool fullscreen = (window->flags & SDL_WINDOW_FULLSCREEN) != 0;
    if (kmsdrm_mode_change(device, window)) {
        SDLOP_SendWindowEvent(window,
                              fullscreen ? SDL_EVENT_WINDOW_ENTER_FULLSCREEN
                                         : SDL_EVENT_WINDOW_LEAVE_FULLSCREEN,
                              0, 0);
        return true;
    }
    return false;
}

static void kmsdrm_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags |= SDL_WINDOW_MINIMIZED;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MINIMIZED, 0, 0);
}

static void kmsdrm_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags |= SDL_WINDOW_MAXIMIZED;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MAXIMIZED, 0, 0);
}

static void kmsdrm_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags &= ~(SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESTORED, 0, 0);
}

static void kmsdrm_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    kmsdrm_ShowWindow(device, window);
}

static void kmsdrm_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (!windata) {
        return;
    }
    windata->clear_color = ((uint32_t)window->clear_r << 16) |
                           ((uint32_t)window->clear_g << 8) |
                           window->clear_b;
    if (windata->sw_active && windata->display) {
        kmsdrm_fill_sw(windata, windata->display->mode.hdisplay,
                       windata->display->mode.vdisplay, windata->clear_color);
        /* if nothing has been shown yet, lighting up immediately is nice */
        if (!windata->crtc_programmed) {
            kmsdrm_present_sw(vid, window);
        }
    }
}

static bool kmsdrm_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    (void)window;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    KMSDRM_DisplayData *dd = windata ? windata->display : NULL;
    if (dd) {
        if (enabled) {
            kmsdrm_hide_cursor(dd);
        } else {
            kmsdrm_show_cursor(dd);
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Events                                                              */
/* ------------------------------------------------------------------ */

/* Expose both wait sources through one pollable fd. SDL's event loop only
 * takes a single video fd, and previously saw the VT pipe but not the DRM fd,
 * so a pageflip completion could not wake SDL_WaitEventTimeout() until the
 * next 10 ms polling tick. epoll is level-triggered: once PumpEvents drains
 * the pipe and drmHandleEvent(), the epoll fd stops being readable. */
static void kmsdrm_event_wake_init(KMSDRM_DeviceData *vid)
{
    vid->event_fd = -1;
#ifdef __linux__
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) {
        return;
    }
    struct epoll_event event;
    memset(&event, 0, sizeof(event));
    event.events = EPOLLIN;
    int added = 0;
    if (kmsdrm_vt_pipe[0] >= 0 &&
        epoll_ctl(ep, EPOLL_CTL_ADD, kmsdrm_vt_pipe[0], &event) == 0) {
        added++;
    }
    if (vid->drm_fd >= 0 &&
        epoll_ctl(ep, EPOLL_CTL_ADD, vid->drm_fd, &event) == 0) {
        added++;
    }
    if (!added) {
        close(ep);
        return;
    }
    vid->event_fd = ep;
#endif /* __linux__ */
}

static void kmsdrm_event_wake_quit(KMSDRM_DeviceData *vid)
{
    if (vid->event_fd >= 0) {
        close(vid->event_fd);
        vid->event_fd = -1;
    }
}

static void kmsdrm_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    (void)timeout_ms;
    KMSDRM_DeviceData *vid = &kmsdrm;

    /* connector hotplug (netlink uevents); no-op when nothing changed.
     * Never reconfigure CRTCs while another VT owns the screen. */
    if (vid->vt_active) {
        KMSDRM_HotplugCheck(vid);
    }

    /* handle VT switch requests (self-pipe; release: drop master,
     * acquire: re-take) */
    kmsdrm_vt_check();

    /* A VT acquire that could not take DRM master immediately is retried
     * here; present paths stay gated until it succeeds. */
    if (vid->vt_acquire_pending && !vid->vt_active && kmsdrm_ensure_master(vid)) {
        kmsdrm_vt_finish_acquire(vid);
    }

    /* drain pending DRM events (page flip completions), non-blocking */
    if (vid->drm_fd >= 0) {
        struct pollfd pfd = { vid->drm_fd, POLLIN, 0 };
        int ret = poll(&pfd, 1, 0);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            drmEventContext ev = { 0 };
            ev.version = DRM_EVENT_CONTEXT_VERSION;
            ev.page_flip_handler2 = KMSDRM_FlipHandler;
            SDLOP_DRM_drmHandleEvent(vid->drm_fd, &ev);
        }
    }
    kmsdrm_flip_reap(vid);

    SDLOP_KeyboardProcessRepeats();

    /* deliver any armed deferred notifications (one-shot, coalesced) */
    KMSDRM_FlushDeferred();

    /* move the hardware cursor to the logically tracked mouse position
     * (SDLop's evdev worker already tracks window-relative coordinates) */
    SDL_Window *focus = sdlop.mouse_focus;
    if (focus && focus->driverdata) {
        KMSDRM_WindowData *windata = (KMSDRM_WindowData *)focus->driverdata;
        float mx = sdlop.mouse_x, my = sdlop.mouse_y;
        if (!sdlop.relative_mode_window && windata->display &&
            (!windata->cursor_pos_valid ||
             windata->cursor_x != mx || windata->cursor_y != my)) {
            kmsdrm_move_cursor(windata->display, mx, my);
            windata->cursor_x = mx;
            windata->cursor_y = my;
            windata->cursor_pos_valid = true;
        }
    }
}

static int kmsdrm_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    /* VT requests and DRM flip completions are both registered on this epoll
     * fd; input arrives via the evdev worker's wake fd. */
    return kmsdrm.event_fd >= 0 ? kmsdrm.event_fd : kmsdrm_vt_pipe[0];
}

/* ------------------------------------------------------------------ */
/* Software window surfaces                                            */
/* ------------------------------------------------------------------ */

static bool kmsdrm_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    KMSDRM_DisplayData *dd = windata ? windata->display : NULL;
    if (!windata || !dd) {
        return SDL_SetError("Invalid window");
    }
    if ((window->flags & SDL_WINDOW_VULKAN) && !SDLOP_VulkanOffload_IsActive()) {
        return SDL_SetError("Vulkan is active: window surface is not presentable");
    }
    if (windata->gl_active) {
        return SDL_SetError("OpenGL is active: window surface is not presentable");
    }
    if ((window->flags & SDL_WINDOW_VULKAN) && !windata->sw_active) {
        if (!kmsdrm_ensure_master(&kmsdrm)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                        "KMSDRM: cannot re-acquire DRM master on %s; modesetting will fail",
                        kmsdrm.devpath);
        }
        bool fullscreen = (window->flags & SDL_WINDOW_FULLSCREEN) != 0;
        dd->mode = kmsdrm_select_mode_for_window(window, dd, fullscreen);
        if (!KMSDRM_EnsureSwScanout(window)) {
            return false;
        }
        window->w = (int)dd->mode.hdisplay;
        window->h = (int)dd->mode.vdisplay;
    }
    if (!windata->sw_active) {
        return SDL_SetError("Software framebuffer is not available");
    }
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)dd->mode.hdisplay, (int)dd->mode.vdisplay,
                                           SDL_PIXELFORMAT_XRGB8888,
                                           windata->sw_map[windata->sw_draw],
                                           (int)windata->sw_pitch);
    if (!s) {
        return false;
    }
    *surface = s;
    return true;
}

static bool kmsdrm_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    (void)rects;
    (void)numrects;
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (!windata) {
        return SDL_SetError("Invalid window");
    }
    if ((window->flags & SDL_WINDOW_VULKAN) && !SDLOP_VulkanOffload_IsActive()) {
        return SDL_SetError("Vulkan is active: window surface is not presentable");
    }
    if (windata->gl_active) {
        return SDL_SetError("OpenGL is active: window surface is not presentable");
    }
    return kmsdrm_present_sw(&kmsdrm, window);
}

static void kmsdrm_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (window->surface) {
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
    KMSDRM_WindowData *windata = (KMSDRM_WindowData *)window->driverdata;
    if (windata) {
        kmsdrm_destroy_dumb(&kmsdrm, windata);
    }
}

/* ------------------------------------------------------------------ */
/* Device init / quit                                                  */
/* ------------------------------------------------------------------ */

static bool kmsdrm_Init(SDLop_VideoDevice *device)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;

    memset(vid, 0, sizeof(*vid));
    vid->drm_fd = -1;
    vid->devindex = -1;
    vid->hotplug_fd = -1;
    vid->event_fd = -1;
    vid->num_displays = 0;
    /* Determined after VT setup: claiming success before kmsdrm_vt_init()
     * left presents enabled even when the console was owned by someone else
     * or the requested VT had not been acquired yet. */
    vid->vt_active = false;

    if (!SDLOP_KMSDRM_LoadSymbols()) {
        return false; /* error set by the loader */
    }

    vid->no_flip = SDLOP_HintFlag("SDLOP_KMSDRM_NOFLIP", false);

    char *path = kmsdrm_find_device();
    if (!path) {
        goto failed;
    }
    snprintf(vid->devpath, sizeof(vid->devpath), "%s", path);
    free(path);

    if (sscanf(vid->devpath, "/dev/dri/card%d", &vid->devindex) != 1) {
        vid->devindex = 0;
    }

    vid->drm_fd = open(vid->devpath, O_RDWR | O_CLOEXEC);
    if (vid->drm_fd < 0) {
        SDL_SetError("Could not open %s: %s", vid->devpath, strerror(errno));
        goto failed;
    }

    /* become DRM master; the modeset path requires it. With
     * SDLOP_KMSDRM_REQUIRE_MASTER=1 (default) refusal is fatal - clearer
     * than failing on the first present; set =0 for the historical
     * warn-and-continue behavior. */
    if (SDLOP_DRM_drmSetMaster) {
        SDLOP_DRM_drmSetMaster(vid->drm_fd);
    }
    if (SDLOP_DRM_drmAuthMagic && SDLOP_DRM_drmAuthMagic(vid->drm_fd, 0) == -EACCES) {
        if (kmsdrm_require_master()) {
            SDL_SetError("KMSDRM: cannot become DRM master of %s "
                         "(set SDLOP_KMSDRM_REQUIRE_MASTER=0 to skip this check)",
                         vid->devpath);
            goto failed_close;
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                    "KMSDRM: no DRM master on %s (another master holds it?); modesetting will fail",
                    vid->devpath);
    }

    if (!kmsdrm_init_displays()) {
        goto failed_close;
    }

#ifdef __linux__
    /* connector hotplug uevents via a non-blocking netlink socket */
    {
        if (SDLOP_HintFlag("SDLOP_KMSDRM_HOTPLUG", true)) {
            int hfd = socket(PF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
                             NETLINK_KOBJECT_UEVENT);
            if (hfd >= 0) {
                struct sockaddr_nl sa;
                memset(&sa, 0, sizeof(sa));
                sa.nl_family = AF_NETLINK;
                sa.nl_groups = 1; /* kernel uevents */
                if (bind(hfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
                    close(hfd);
                } else {
                    vid->hotplug_fd = hfd;
                }
            }
        }
    }
#endif

    uint64_t async_flip = 0;
    if (SDLOP_DRM_drmGetCap(vid->drm_fd, DRM_CAP_ASYNC_PAGE_FLIP, &async_flip) == 0) {
        vid->async_pageflip_support = async_flip != 0;
    }

    /* Master is kept: it is what the modesets, the dumb-buffer scanout and the
     * hardware cursor need (dropping it turns every later ioctl into ENXIO and
     * the cursor silently disappears). A Vulkan window needs it handed over at
     * the moment it is created, not during init - see kmsdrm_CreateWindow(). */
    if (kmsdrm_vt_init()) {
        /* With VT_PROCESS installed, only present when our VT is actually on
         * screen; otherwise wait for the acquire signal. */
        vid->vt_active = kmsdrm_vt_num <= 0 ||
                         kmsdrm_vt_active_number(kmsdrm_vt_console_fd) == kmsdrm_vt_num;
        if (!vid->vt_active) {
            kmsdrm_log("KMSDRM: VT %d is not active yet; waiting for the acquire signal",
                       kmsdrm_vt_num);
        }
    } else if (kmsdrm_vt_refused) {
        /* Another program owns the console: leave its pixels alone, like the
         * fbdev driver does. */
        vid->vt_active = false;
    } else {
        /* No VT layer (e.g. ssh/no console): direct KMS output is fine. */
        vid->vt_active = true;
    }
    kmsdrm_event_wake_init(vid);

    vid->video_init = true;
    return true;

failed_close:
    kmsdrm_vt_shutdown();
    kmsdrm_deinit_displays(); /* tears down any displays we managed to add */
    if (vid->hotplug_fd >= 0) {
        close(vid->hotplug_fd);
        vid->hotplug_fd = -1;
    }
failed:
    SDLOP_KMSDRM_UnloadSymbols();
    return false;
}

static void kmsdrm_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    KMSDRM_DeviceData *vid = &kmsdrm;

    if (vid->hotplug_fd >= 0) {
        close(vid->hotplug_fd);
        vid->hotplug_fd = -1;
    }
    /* windows are destroyed by the core before this runs; abandon any flip
     * whose event never arrived so its cookie and buffers are not leaked */
    kmsdrm_flip_drain(vid);
    kmsdrm_event_wake_quit(vid);
    vid->vt_active = false;
    kmsdrm_deinit_displays();      /* restores the CRTC, destroys cursor bo */
    KMSDRM_XCursorQuit();          /* drop the cached XCursor theme */
    kmsdrm_cursor_state_reset();
    kmsdrm_vt_shutdown();          /* restore VT_AUTO mode on /dev/tty */
    if (vid->gbm_dev) {
        SDLOP_GBM_gbm_device_destroy(vid->gbm_dev);
        vid->gbm_dev = NULL;
        vid->gbm_init = false;
    }
    KMSDRM_GL_Deinit();            /* eglTerminate (if any) + EGL/GBM symbol unload */
    SDLOP_GBM_UnloadSymbols();
    SDLOP_KMSDRM_UnloadSymbols();
    vid->video_init = false;
}

/* ------------------------------------------------------------------ */
/* GL thunks (implemented in sdlop_kmsdrm_gl.c)                        */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Driver registration                                                  */
/* ------------------------------------------------------------------ */

SDLop_VideoDevice SDLop_kmsdrm_device = {
    "kmsdrm",
    kmsdrm_Init,
    kmsdrm_Quit,
    kmsdrm_CreateWindow,
    kmsdrm_DestroyWindow,
    kmsdrm_ShowWindow,
    kmsdrm_HideWindow,
    kmsdrm_SetWindowTitle,
    kmsdrm_SetWindowSize,
    kmsdrm_SetWindowPosition,
    kmsdrm_MinimizeWindow,
    kmsdrm_MaximizeWindow,
    kmsdrm_RestoreWindow,
    kmsdrm_SetWindowFullscreen,
    kmsdrm_RaiseWindow,
    kmsdrm_SetWindowClearColor,
    kmsdrm_SetWindowRelativeMouseMode,
    kmsdrm_PumpEvents,
    kmsdrm_GetEventFD,
    kmsdrm_CreateWindowFramebuffer,
    kmsdrm_UpdateWindowFramebuffer,
    kmsdrm_DestroyWindowFramebuffer,
    /* OpenGL (EGL/GBM, implemented in sdlop_kmsdrm_gl.c) */
    KMSDRM_GL_CreateContext,
    KMSDRM_GL_MakeCurrent,
    KMSDRM_GL_SwapBuffers,
    KMSDRM_GL_DeleteContext,
    KMSDRM_GL_GetProcAddress,
    KMSDRM_GL_SetSwapInterval,
    KMSDRM_GL_GetSwapInterval,
    .GL_GetAttribute = NULL,
    /* Vulkan (VK_KHR_surface + VK_KHR_display) - sdlop_kmsdrm_vulkan.c */
    SDLOP_KMSDRM_Vulkan_CreateSurface,
    SDLOP_KMSDRM_Vulkan_GetInstanceExtensions,
    /* optional hooks */
    .Vulkan_GetPresentationSupport = NULL,
    .EGL_GetDisplay = KMSDRM_EGL_GetDisplay,
    .EGL_GetConfig = KMSDRM_EGL_GetConfig,
    .EGL_GetWindowSurface = KMSDRM_EGL_GetWindowSurface,
    .CreateCursor = kmsdrm_CreateCursor,
    .FreeCursor = kmsdrm_FreeCursor,
    .ShowCursor = kmsdrm_ShowCursor,
};
