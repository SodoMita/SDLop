/* SDLop - fbdev console (VT) ownership. Split from
   sdlop_fbdev.c at its section banners. */
/*
  SDLop - fbdev (Linux framebuffer) video driver.

  Talks to /dev/fbNN with ioctl() + mmap() only: no library and no header
  beyond the kernel uapi ones, so the core keeps its "dlopen everything
  optional" promise and nothing is added to the build probes.

  Console semantics (what makes fbdev a console driver instead of a picture
  on top of someone else's terminal):

    - the framebuffer has exactly one mode, the one the kernel programmed, so
      every window request snaps back to it;
    - the driver owns the VT it was started on: KD_GRAPHICS + K_OFF, so fbcon
      and the console keyboard handler do not draw over the picture and
      Ctrl-C does not reach a shell underneath;
    - switching away (Ctrl+Alt+Fn) puts KD_TEXT, the previous keyboard mode
      and no leftover cursor back, then hands the VT to the kernel;
      switching back retakes the console and asks the app to repaint;
    - quitting restores KD_TEXT, the keyboard mode and VT_AUTO;
    - the software cursor is composited into a private frame, not painted
      straight onto the displayed scanout, so cursor motion cannot expose a
      frame with the pointer missing. The dirty rectangle is copied to the
      card after FBIO_WAITFORVSYNC where the driver supports it.

  It never activates a VT on its own: rendering happens where the user already
  is. SDLOP_FBDEV_VT_SWITCH=1 (or $TTYNO=<n>) opts into activating a VT.
  SDLOP_FBDEV_TAKEOVER=0 disables the console takeover entirely (development
  over a serial console), SDLOP_FBDEV_CONSOLE_KEYS=0 leaves the kernel keyboard
  handler in place (so terminal input keeps working), and
  SDLOP_FBDEV_CURSOR=0 disables the software cursor.

  Headless verification: with SDLOP_FBDEV_DUMP=<file.ppm> the driver opens no
  device and keeps the scanout in RAM (SDLOP_FBDEV_SIZE=WxH, default
  1024x768), dumping every presented frame as binary P6. That is what
  tests/test_fbdev.c runs in CI. SDLOP_FBDEV_PATH points the driver at
  another device node.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_fbdev_internal.h"

#if defined(__linux__)

/* ------------------------------------------------------------------ */
/* Console (VT) ownership                                             */
/* ------------------------------------------------------------------ */

void fbdev_vt_signal(int signum)
{
    if (signum == fbdev.vt.rel_sig) {
        fbdev_vt_rel_pending = 1;
    } else if (signum == fbdev.vt.acq_sig) {
        fbdev_vt_acq_pending = 1;
    }
}

bool fbdev_vt_signal_free(int signum)
{
    struct sigaction current;

    memset(&current, 0, sizeof(current));
    if (sigaction(signum, NULL, &current) != 0) {
        return false;
    }
    return current.sa_handler == SIG_DFL;
}

int fbdev_vt_find_signal(int exclude)
{
#ifdef SIGRTMIN
    for (int signum = SIGRTMIN + 2; signum <= SIGRTMAX; signum++) {
        if (signum != exclude && fbdev_vt_signal_free(signum)) {
            return signum;
        }
    }
#endif
    if (exclude != SIGUSR1 && fbdev_vt_signal_free(SIGUSR1)) {
        return SIGUSR1;
    }
    if (exclude != SIGUSR2 && fbdev_vt_signal_free(SIGUSR2)) {
        return SIGUSR2;
    }
    return 0;
}

bool fbdev_vt_take_signals(void)
{
    struct sigaction action;
    sigset_t mask;

    fbdev_vt_rel_pending = 0;
    fbdev_vt_acq_pending = 0;

    memset(&action, 0, sizeof(action));
    action.sa_handler = fbdev_vt_signal;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);

    if (sigaction(fbdev.vt.rel_sig, &action, &fbdev.vt.old_rel) != 0) {
        return false;
    }
    if (sigaction(fbdev.vt.acq_sig, &action, &fbdev.vt.old_acq) != 0) {
        sigaction(fbdev.vt.rel_sig, &fbdev.vt.old_rel, NULL);
        return false;
    }
    fbdev.vt.handlers_installed = true;

    sigemptyset(&mask);
    sigaddset(&mask, fbdev.vt.rel_sig);
    sigaddset(&mask, fbdev.vt.acq_sig);
    if (pthread_sigmask(SIG_BLOCK, &mask, &fbdev.vt.saved_mask) != 0) {
        fbdev_log("cannot block the VT signals; falling back to handlers");
        return true; /* the handlers still work on their own */
    }
    fbdev.vt.mask_saved = true;

    fbdev.vt.signal_fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (fbdev.vt.signal_fd < 0) {
        fbdev_log("signalfd failed (%s); using the handler flag", strerror(errno));
        SDLOP_VTRestoreSignalMask(&fbdev.vt.saved_mask, fbdev.vt.rel_sig, fbdev.vt.acq_sig);
        fbdev.vt.mask_saved = false;
    }
    return true;
}

void fbdev_vt_drop_signals(void)
{
    if (fbdev.vt.signal_fd >= 0) {
        close(fbdev.vt.signal_fd);
        fbdev.vt.signal_fd = -1;
    }
    if (fbdev.vt.mask_saved) {
        SDLOP_VTRestoreSignalMask(&fbdev.vt.saved_mask, fbdev.vt.rel_sig, fbdev.vt.acq_sig);
        fbdev.vt.mask_saved = false;
    }
    if (fbdev.vt.handlers_installed) {
        sigaction(fbdev.vt.rel_sig, &fbdev.vt.old_rel, NULL);
        sigaction(fbdev.vt.acq_sig, &fbdev.vt.old_acq, NULL);
        fbdev.vt.handlers_installed = false;
    }
}

/* Take the console: graphics mode + keyboard off, so fbcon and the console
   keyboard handler stay out of the way while we own the VT. This is the
   default; SDLOP_FBDEV_CONSOLE_KEYS=0 keeps the kernel handler (and terminal
   input) alive. K_OFF is only safe when SDLop has a raw keyboard to receive
   keys and forward Ctrl+Alt+Fn, so a missing/unavailable raw keyboard still
   falls back to the kernel handler. */
void fbdev_console_take(void)
{
    if (fbdev.vt.fd < 0) {
        return;
    }
    /* a VT switch while we were away switches the console back to text, so
       do not trust our own flag here */
    {
        int mode = -1;
        if (ioctl(fbdev.vt.fd, KDGETMODE, &mode) == 0 && mode == KD_GRAPHICS) {
            fbdev.vt.graphics = true;
            return; /* already ours: mode and keyboard are as we left them */
        }
    }
    if (fbdev.vt.saved_kbmode < 0) {
        int kbmode = 0;
        if (ioctl(fbdev.vt.fd, KDGKBMODE, &kbmode) == 0) {
            fbdev.vt.saved_kbmode = kbmode;
        }
    }
    fbdev.vt.kb_off = fbdev.console_keys && SDLOP_RawInputHasKeyboard();
    if (!fbdev.console_keys) {
        fbdev_log("console keyboard left alone (SDLOP_FBDEV_CONSOLE_KEYS=0)");
    } else if (!fbdev.vt.kb_off) {
        fbdev_log("no raw keyboard of our own (raw input off/unavailable): "
                  "leaving the console keyboard alone so Ctrl+Alt+Fn keeps working");
    } else if (fbdev.vt.saved_kbmode >= 0 && ioctl(fbdev.vt.fd, KDSKBMODE, K_OFF) != 0) {
        fbdev_log("KDSKBMODE K_OFF failed: %s", strerror(errno));
        fbdev.vt.kb_off = false;
    } else {
        fbdev.vt.kb_off = fbdev.vt.saved_kbmode >= 0;
    }
    if (ioctl(fbdev.vt.fd, KDSETMODE, KD_GRAPHICS) != 0) {
        fbdev_log("KDSETMODE KD_GRAPHICS failed: %s", strerror(errno));
        return;
    }
    fbdev.vt.graphics = true;
    if (fbdev.vt.kb_off) {
        /* the console keyboard is in K_OFF, so raw input is the only way the
           application sees keys - and it has to forward Ctrl+Alt+Fn for us */
        SDLOP_RawInputAttachConsole(fbdev.vt.fd);
        fbdev.vt.raw_attached = true;
    }
    {
        int mode = -1;
        if (ioctl(fbdev.vt.fd, KDGETMODE, &mode) == 0 && mode != KD_GRAPHICS) {
            fbdev_log("VT %d reports mode %d right after KD_GRAPHICS", fbdev.vt.num, mode);
        }
    }
}

/* Give the console back in text mode with its keyboard handler restored. */
void fbdev_console_release(void)
{
    if (fbdev.vt.fd < 0) {
        return;
    }
    fbdev_cursor_erase();
    if (fbdev.vt.raw_attached) {
        SDLOP_RawInputDetachConsole();
        fbdev.vt.raw_attached = false;
    }
    if (fbdev.vt.graphics) {
        if (ioctl(fbdev.vt.fd, KDSETMODE, KD_TEXT) != 0) {
            fbdev_log("KDSETMODE KD_TEXT failed: %s", strerror(errno));
        }
        fbdev.vt.graphics = false;
    }
    if (fbdev.vt.kb_off && fbdev.vt.saved_kbmode >= 0) {
        if (ioctl(fbdev.vt.fd, KDSKBMODE, fbdev.vt.saved_kbmode) != 0) {
            fbdev_log("KDSKBMODE restore failed: %s", strerror(errno));
        }
    }
    fbdev.vt.kb_off = false;
}

/* VT switch requested by the kernel: hand the console over. */
void fbdev_vt_release(void)
{
    if (fbdev.vt.fd < 0) {
        return;
    }
    fbdev.vt.active = false;
    fbdev_console_release();
    if (fbdev.vt.process_mode && ioctl(fbdev.vt.fd, VT_RELDISP, 1) != 0) {
        fbdev_log("VT_RELDISP(1) failed: %s", strerror(errno));
    }
}

/* Coming back: retake the console and repaint from the window surface. */
void fbdev_vt_acquire(void)
{
    if (fbdev.vt.fd < 0) {
        return;
    }
    fbdev.vt.active = true;
    fbdev_console_take();
    if (fbdev.vt.process_mode && ioctl(fbdev.vt.fd, VT_RELDISP, VT_ACKACQ) != 0) {
        fbdev_log("VT_RELDISP(VT_ACKACQ) failed: %s", strerror(errno));
    }
    fbdev_refresh();
    SDL_Window *window = fbdev_onscreen_window();
    if (window) {
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_EXPOSED, 0, 0);
    }
}

bool fbdev_vt_onscreen(int fd, int num)
{
    struct vt_stat state;

    if (num <= 0) {
        return false;
    }
    memset(&state, 0, sizeof(state));
    if (ioctl(fd, VT_GETSTATE, &state) != 0) {
        return true; /* cannot tell: assume we are visible */
    }
    return state.v_active == (unsigned short)num;
}

/* Open a console device only if it really is a virtual terminal: the VT
   ioctls are the test (a serial port has a kbd type but no VT). */
int fbdev_open_vt(const char *path, int *vt_num)
{
    const int fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
    struct vt_mode mode;
    struct vt_stat state;

    if (fd < 0) {
        return -1;
    }
    memset(&mode, 0, sizeof(mode));
    if (ioctl(fd, VT_GETMODE, &mode) != 0) {
        close(fd);
        return -1; /* not a VT (e.g. /dev/tty bound to a serial console) */
    }
    if (vt_num) {
        memset(&state, 0, sizeof(state));
        *vt_num = (ioctl(fd, VT_GETSTATE, &state) == 0) ? (int)state.v_active : 0;
    }
    return fd;
}

/* Which VT to own. $TTYNO names one, then the controlling VT, then the VT
   on screen, otherwise the first usable console, otherwise a free one from
   VT_OPENQRY. Nothing here activates a VT: the picture appears where the user
   already is, which is the whole point of not being kmsdrm's VT_ACTIVATE. */
bool fbdev_vt_open_target(void)
{
    const char *ttyno = SDL_GetHint("TTYNO");
    char path[32];

    if (ttyno && *ttyno) {
        char *end = NULL;
        const unsigned long wanted = SDL_strtoul(ttyno, &end, 10);
        if (wanted == 0 || !end || *end != '\0' || wanted > 63) {
            fbdev_log("invalid $TTYNO '%s'; ignoring", ttyno);
        } else {
            SDL_snprintf(path, sizeof(path), "/dev/tty%lu", wanted);
            fbdev.vt.fd = fbdev_open_vt(path, NULL);
            if (fbdev.vt.fd >= 0) {
                fbdev.vt.num = (int)wanted;
                return true;
            }
            fbdev_log("$TTYNO console %s is not usable: %s", path, strerror(errno));
        }
    }

    /* Prefer the controlling VT even when a different VT is on screen.
       TIOCGDEV resolves /dev/tty to its actual device, unlike VT_GETSTATE,
       which reports the foreground VT rather than this fd's identity. */
    int controlling = fbdev_open_vt("/dev/tty", NULL);
    if (controlling >= 0) {
        unsigned int dev = 0;
        if (ioctl(controlling, TIOCGDEV, &dev) == 0 && major(dev) == 4 &&
            minor(dev) > 0 && minor(dev) <= 63) {
            fbdev.vt.fd = controlling;
            fbdev.vt.num = (int)minor(dev);
            return true;
        }
        close(controlling);
    }

    /* the active VT, as the kernel reports it through /dev/tty0 */
    int active = 0;
    const int tty0 = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (tty0 >= 0) {
        struct vt_stat state;
        memset(&state, 0, sizeof(state));
        if (ioctl(tty0, VT_GETSTATE, &state) == 0) {
            active = (int)state.v_active;
        } else {
            fbdev_log("VT_GETSTATE on /dev/tty0 failed: %s", strerror(errno));
        }
    }
    if (active > 0) {
        char path_active[32];
        SDL_snprintf(path_active, sizeof(path_active), "/dev/tty%d", active);
        fbdev.vt.fd = fbdev_open_vt(path_active, NULL);
        if (fbdev.vt.fd >= 0) {
            fbdev.vt.num = active;
        } else {
            fbdev_log("cannot open the active VT %s: %s", path_active, strerror(errno));
        }
    }
    if (fbdev.vt.fd < 0 && tty0 >= 0) {
        /* /dev/tty0 works for the takeover even when the numbered node does
           not exist yet; the VT number is the one we just read */
        fbdev.vt.fd = tty0;
        fbdev.vt.num = active;
    } else if (tty0 >= 0) {
        close(tty0);
    }
    if (fbdev.vt.fd >= 0) {
        return true;
    }

    for (int n = 1; n <= 63; n++) {
        SDL_snprintf(path, sizeof(path), "/dev/tty%d", n);
        fbdev.vt.fd = fbdev_open_vt(path, NULL);
        if (fbdev.vt.fd >= 0) {
            fbdev.vt.num = n;
            return true;
        }
    }

    /* last resort: ask the kernel for an unused VT (still no activation) */
    const int tty0b = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (tty0b >= 0) {
        int free_vt = 0;
        if (ioctl(tty0b, VT_OPENQRY, &free_vt) == 0 && free_vt > 0 && free_vt <= 63) {
            SDL_snprintf(path, sizeof(path), "/dev/tty%d", free_vt);
            fbdev.vt.fd = fbdev_open_vt(path, NULL);
            if (fbdev.vt.fd >= 0) {
                fbdev.vt.num = free_vt;
                close(tty0b);
                return true;
            }
        }
        close(tty0b);
    }
    return false;
}

/* Set up console ownership. Failure is not fatal: the picture still appears
   on the framebuffer, only VT switching is left to the kernel. */
void fbdev_vt_setup(void)
{
    fbdev.vt.fd = -1;
    fbdev.vt.saved_kbmode = -1;
    fbdev.vt.signal_fd = -1;
    fbdev.vt.active = true;

    if (fbdev.dump) {
        return;
    }
    if (!fbdev_replace8("SDLOP_FBDEV_TAKEOVER", true)) {
        fbdev_log("console takeover disabled (SDLOP_FBDEV_TAKEOVER)");
        return;
    }
    if (!fbdev_vt_open_target()) {
        fbdev_log("no VT console available; VT switching left to the kernel");
        return;
    }

    char kbtype = 0;
    if (ioctl(fbdev.vt.fd, KDGKBTYPE, &kbtype) != 0 || (kbtype != KB_101 && kbtype != KB_84)) {
        fbdev_log("%s is not a keyboard console; leaving VT_AUTO",
                  fbdev.vt.num ? "the VT" : "/dev/tty");
        close(fbdev.vt.fd);
        fbdev.vt.fd = -1;
        return;
    }

    /* Refuse a VT that is already somebody else's console: a graphics-mode VT
       or one driven in VT_PROCESS belongs to another program (compositor,
       kiosk, another SDL app). Taking it over would put KD_TEXT and VT_AUTO
       onto their screen when we quit. */
    {
        int mode = -1;
        struct vt_mode existing;
        memset(&existing, 0, sizeof(existing));
        if ((ioctl(fbdev.vt.fd, KDGETMODE, &mode) == 0 && mode == KD_GRAPHICS) ||
            (ioctl(fbdev.vt.fd, VT_GETMODE, &existing) == 0 && existing.mode == VT_PROCESS)) {
            fbdev.vt.refused = true;
            fbdev_log("VT %d is already owned by another program (mode=%d vt_mode=%d); "
                      "leaving console and scanout alone (SDLOP_FBDEV_TAKEOVER=0 overrides)", fbdev.vt.num, mode, (int)existing.mode);
            close(fbdev.vt.fd);
            fbdev.vt.fd = -1;
            return;
        }
    }

    if (fbdev.vt.num == 0) {
        struct vt_stat state;
        memset(&state, 0, sizeof(state));
        if (ioctl(fbdev.vt.fd, VT_GETSTATE, &state) == 0) {
            fbdev.vt.num = (int)state.v_active;
        }
    }

    fbdev.vt.rel_sig = fbdev_vt_find_signal(0);
    fbdev.vt.acq_sig = fbdev_vt_find_signal(fbdev.vt.rel_sig);
    if (!fbdev.vt.rel_sig || !fbdev.vt.acq_sig) {
        fbdev_log("no free signals for VT switching; leaving VT_AUTO");
        fbdev.vt.rel_sig = fbdev.vt.acq_sig = 0;
        close(fbdev.vt.fd);
        fbdev.vt.fd = -1;
        return;
    }
    if (!fbdev_vt_take_signals()) {
        fbdev_log("cannot take the VT signals; leaving VT_AUTO");
        fbdev_vt_drop_signals();
        fbdev.vt.rel_sig = fbdev.vt.acq_sig = 0;
        close(fbdev.vt.fd);
        fbdev.vt.fd = -1;
        return;
    }

    struct vt_mode mode;
    memset(&mode, 0, sizeof(mode));
    mode.mode = VT_PROCESS;
    mode.relsig = (short)fbdev.vt.rel_sig;
    mode.acqsig = (short)fbdev.vt.acq_sig;
    mode.frsig = 0;
    if (ioctl(fbdev.vt.fd, VT_SETMODE, &mode) != 0) {
        fbdev_log("VT_SETMODE(VT_PROCESS) failed (%s); leaving VT_AUTO", strerror(errno));
        fbdev_vt_drop_signals();
        fbdev.vt.rel_sig = fbdev.vt.acq_sig = 0;
        close(fbdev.vt.fd);
        fbdev.vt.fd = -1;
        return;
    }
    fbdev.vt.process_mode = true;

    fbdev_console_take();
    fbdev.vt.active = fbdev_vt_onscreen(fbdev.vt.fd, fbdev.vt.num);

    /* opt-in: switch to the VT we were asked to run on */
    const bool want_switch = fbdev_replace8("SDLOP_FBDEV_VT_SWITCH", false) ||
                             (SDL_GetHint("TTYNO") && *SDL_GetHint("TTYNO"));
    if (want_switch && fbdev.vt.num > 0 && !fbdev.vt.active) {
        if (ioctl(fbdev.vt.fd, VT_ACTIVATE, fbdev.vt.num) == 0) {
            /* asynchronous on purpose: VT_WAITACTIVE would block until this
               process acknowledges the acquire from the event loop, which has
               not started yet */
            fbdev_log("asked for VT %d", fbdev.vt.num);
        } else {
            fbdev_log("VT_ACTIVATE(%d) failed: %s", fbdev.vt.num, strerror(errno));
        }
    }
    if (!fbdev.vt.active) {
        fbdev_log("VT %d is not the one on screen; the picture appears when it is", fbdev.vt.num);
    }
    fbdev_log("console on VT %d (relsig=%d acqsig=%d)", fbdev.vt.num,
              fbdev.vt.rel_sig, fbdev.vt.acq_sig);
}

/* Undo everything fbdev_vt_setup did: text mode, keyboard back, VT_AUTO. */
void fbdev_vt_shutdown(void)
{
    if (fbdev.vt.fd >= 0) {
        fbdev_console_release(); /* KD_TEXT, keyboard back, cursor gone */
        if (fbdev.vt.process_mode) {
            struct vt_mode mode;
            memset(&mode, 0, sizeof(mode));
            mode.mode = VT_AUTO;
            if (ioctl(fbdev.vt.fd, VT_SETMODE, &mode) != 0) {
                fbdev_log("VT_SETMODE(VT_AUTO) failed: %s", strerror(errno));
            }
            fbdev.vt.process_mode = false;
        }
        close(fbdev.vt.fd);
        fbdev.vt.fd = -1;
    }
    fbdev_vt_drop_signals();
    fbdev.vt.rel_sig = fbdev.vt.acq_sig = 0;
}

/* Drain VT switch requests: signalfd first, handler flags as a fallback. */
void fbdev_vt_pump(void)
{
    if (fbdev.vt.fd < 0) {
        return;
    }
    bool release = false, acquire = false;

    if (fbdev.vt.signal_fd >= 0) {
        for (;;) {
            struct signalfd_siginfo info;
            const ssize_t got = read(fbdev.vt.signal_fd, &info, sizeof(info));
            if (got != (ssize_t)sizeof(info)) {
                break; /* EAGAIN, or a short read we cannot use */
            }
            if (info.ssi_signo == (Uint32)fbdev.vt.rel_sig) {
                release = true;
            } else if (info.ssi_signo == (Uint32)fbdev.vt.acq_sig) {
                acquire = true;
            }
        }
    }
    if (fbdev_vt_rel_pending) {
        fbdev_vt_rel_pending = 0;
        release = true;
    }
    if (fbdev_vt_acq_pending) {
        fbdev_vt_acq_pending = 0;
        acquire = true;
    }
    if (release) {
        fbdev_log("VT release requested");
        fbdev_vt_release();
    }
    if (acquire) {
        fbdev_log("VT acquire requested");
        fbdev_vt_acquire();
    }
}

#endif /* __linux__ */
