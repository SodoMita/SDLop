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

#include "internal/sdlop_internal.h"
#include "sdlop_fbdev_internal.h"

#if defined(__linux__)


FBDEV_DeviceData sdlop_fbdev;
volatile sig_atomic_t fbdev_vt_rel_pending;
volatile sig_atomic_t fbdev_vt_acq_pending;

#define FBDEV_DEFAULT_W 1024
#define FBDEV_DEFAULT_H 768
#define FBDEV_MAX_DIM 16384

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

 void fbdev_log(const char *fmt, ...)
{
    va_list ap;
    char text[512];

    va_start(ap, fmt);
    SDL_vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "fbdev: %s", text);
}

 bool fbdev_replace8(const char *name, bool fallback)
{
    const char *value = SDL_GetHint(name);

    if (!value || !*value) {
        return fallback;
    }
    if (SDL_strcasecmp(value, "0") == 0 || SDL_strcasecmp(value, "off") == 0 ||
        SDL_strcasecmp(value, "no") == 0 || SDL_strcasecmp(value, "false") == 0) {
        return false;
    }
    if (SDL_strcasecmp(value, "1") == 0 || SDL_strcasecmp(value, "on") == 0 ||
        SDL_strcasecmp(value, "yes") == 0 || SDL_strcasecmp(value, "true") == 0) {
        return true;
    }
    return fallback;
}

 bool fbdev_scanout_ready(void)
{
    return sdlop_fbdev.scanout.pixels != NULL;
}

static void fbdev_scanout_free(void)
{
    if (sdlop_fbdev.scanout.mapped && sdlop_fbdev.scanout.pixels) {
        munmap(sdlop_fbdev.scanout.pixels, sdlop_fbdev.scanout.length);
    }
    sdlop_fbdev.scanout.pixels = NULL;
    sdlop_fbdev.scanout.mapped = false;
}

static void fbdev_buffers_free(void)
{
    fbdev_scanout_free();
    free(sdlop_fbdev.ram);
    sdlop_fbdev.ram = NULL;
    sdlop_fbdev.ram_size = 0;
    free(sdlop_fbdev.frame);
    sdlop_fbdev.frame = NULL;
    sdlop_fbdev.frame_size = 0;
    sdlop_fbdev.dirty = (SDL_Rect){ 0, 0, 0, 0 };
    sdlop_fbdev.dirty_live = false;
}

/* ------------------------------------------------------------------ */
/* Device setup                                                        */
/* ------------------------------------------------------------------ */

static bool fbdev_alloc8(Uint8 **slot, size_t *size, size_t bytes)
{
    free(*slot);
    *slot = NULL;
    *size = 0;
    if (bytes == 0) {
        return true;
    }
    *slot = (Uint8 *)calloc(1, bytes);
    if (!*slot) {
        return SDL_OutOfMemory();
    }
    *size = bytes;
    return true;
}

static bool fbdev_open_device(const char *path)
{
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;

    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return SDL_SetError("fbdev: cannot open %s: %s", path, strerror(errno));
    }
    if (ioctl(fd, FBIOGET_FSCREENINFO, &fix) < 0) {
        SDL_SetError("fbdev: FBIOGET_FSCREENINFO failed: %s", strerror(errno));
        close(fd);
        return false;
    }
    if (ioctl(fd, FBIOGET_VSCREENINFO, &var) < 0) {
        SDL_SetError("fbdev: FBIOGET_VSCREENINFO failed: %s", strerror(errno));
        close(fd);
        return false;
    }
    if (var.bits_per_pixel != 16 && var.bits_per_pixel != 24 && var.bits_per_pixel != 32) {
        SDL_SetError("fbdev: unsupported colour depth (%u bpp)", var.bits_per_pixel);
        close(fd);
        return false;
    }
    if (var.xres == 0 || var.yres == 0 || var.xres > FBDEV_MAX_DIM || var.yres > FBDEV_MAX_DIM ||
        fix.line_length == 0 || var.yres_virtual == 0) {
        SDL_SetError("fbdev: implausible mode %ux%u (stride %u, virtual height %u)",
                     var.xres, var.yres, fix.line_length, var.yres_virtual);
        close(fd);
        return false;
    }
    const size_t min_pitch = (size_t)var.xres * ((size_t)var.bits_per_pixel / 8u);
    if ((size_t)fix.line_length < min_pitch) {
        SDL_SetError("fbdev: stride %u is too small for %u px at %u bpp",
                     fix.line_length, var.xres, var.bits_per_pixel);
        close(fd);
        return false;
    }
    const Uint64 length = (Uint64)fix.line_length * (Uint64)var.yres_virtual;
    if (length == 0 || length > (Uint64)SIZE_MAX) {
        SDL_SetError("fbdev: unusable scanout size");
        close(fd);
        return false;
    }

    /* validate the layout before believing it: a channel wider than a byte
       would make the shifting below shift by a negative amount, and offsets
       past the pixel would scribble on the next pixel */
    const char *layout_error = NULL;
    if (fix.type != FB_TYPE_PACKED_PIXELS || fix.visual != FB_VISUAL_TRUECOLOR) {
        layout_error = "requires a packed true-colour visual";
    } else if (var.nonstd || var.grayscale) {
        layout_error = "nonstandard or greyscale mode";
    } else if (var.red.msb_right || var.green.msb_right || var.blue.msb_right) {
        layout_error = "reversed channel bit order";
    } else if (!var.red.length || !var.green.length || !var.blue.length) {
        layout_error = "empty RGB channel";
    } else if (var.red.length > 8 || var.green.length > 8 || var.blue.length > 8) {
        layout_error = "channel wider than 8 bits";
    } else if (var.red.offset > var.bits_per_pixel - var.red.length ||
               var.green.offset > var.bits_per_pixel - var.green.length ||
               var.blue.offset > var.bits_per_pixel - var.blue.length) {
        layout_error = "channel extends beyond the pixel";
    }
    if (layout_error) {
        SDL_SetError("fbdev: unusable pixel layout (bpp %u, R%u/%u G%u/%u B%u/%u): %s",
                     var.bits_per_pixel, var.red.offset, var.red.length,
                     var.green.offset, var.green.length, var.blue.offset, var.blue.length,
                     layout_error);
        close(fd);
        return false;
    }

    const Uint32 rm = ((1u << var.red.length) - 1u) << var.red.offset;
    const Uint32 gm = ((1u << var.green.length) - 1u) << var.green.offset;
    const Uint32 bm = ((1u << var.blue.length) - 1u) << var.blue.offset;
    if ((rm & gm) || (rm & bm) || (gm & bm)) {
        close(fd);
        return SDL_SetError("fbdev: overlapping colour channels");
    }

    sdlop_fbdev.fd = fd;
    SDL_strlcpy(sdlop_fbdev.path, path, sizeof(sdlop_fbdev.path));
    sdlop_fbdev.layout.bpp = (int)var.bits_per_pixel;
    sdlop_fbdev.layout.bytes = sdlop_fbdev.layout.bpp / 8;
    sdlop_fbdev.layout.r_off = (Uint8)var.red.offset;
    sdlop_fbdev.layout.r_len = (Uint8)var.red.length;
    sdlop_fbdev.layout.g_off = (Uint8)var.green.offset;
    sdlop_fbdev.layout.g_len = (Uint8)var.green.length;
    sdlop_fbdev.layout.b_off = (Uint8)var.blue.offset;
    sdlop_fbdev.layout.b_len = (Uint8)var.blue.length;
    sdlop_fbdev.layout.native = (sdlop_fbdev.layout.bpp == 32 &&
                           var.red.offset == 16 && var.red.length == 8 &&
                           var.green.offset == 8 && var.green.length == 8 &&
                           var.blue.offset == 0 && var.blue.length == 8);

    /* the console may have been left scrolled: the visible window starts at
       (xoffset, yoffset) inside the memory, so present there and nowhere
       else. We never scroll ourselves. */
    if ((Uint64)var.xoffset + var.xres > var.xres_virtual ||
        ((Uint64)var.xoffset + var.xres) * (var.bits_per_pixel / 8u) > fix.line_length ||
        (Uint64)var.yoffset + var.yres > var.yres_virtual ||
        ((Uint64)var.yoffset + var.yres) * fix.line_length > length ||
        (fix.smem_len && length > fix.smem_len) || var.vmode & FB_VMODE_YWRAP) {
        close(fd);
        sdlop_fbdev.fd = -1;
        return SDL_SetError("fbdev: visible framebuffer or panning offset is out of range");
    }
    sdlop_fbdev.pan_x = (int)var.xoffset;
    sdlop_fbdev.pan_y = (int)var.yoffset;
    if (sdlop_fbdev.pan_x || sdlop_fbdev.pan_y) {
        fbdev_log("console left scrolled to %dx%d; presenting at that offset",
                  sdlop_fbdev.pan_x, sdlop_fbdev.pan_y);
    }

    void *map = mmap(NULL, (size_t)length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        /* the card refuses the mapping but the mode is still ours: keep
           painting in RAM so the app runs, and say so once */
        fbdev_log("mmap of %s failed (%s); frames stay in RAM", path, strerror(errno));
        map = NULL;
    }

    sdlop_fbdev.scanout.w = (int)var.xres;
    sdlop_fbdev.scanout.h = (int)var.yres;
    sdlop_fbdev.scanout.pitch = (size_t)fix.line_length;
    sdlop_fbdev.scanout.length = (size_t)length;
    sdlop_fbdev.scanout.mapped = (map != NULL);

    bool ok = true;
    if (map) {
        sdlop_fbdev.scanout.pixels = (Uint8 *)map;
    } else {
        ok = fbdev_alloc8(&sdlop_fbdev.ram, &sdlop_fbdev.ram_size, (size_t)length);
        sdlop_fbdev.scanout.pixels = sdlop_fbdev.ram;
        if (ok) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                        "fbdev: %s cannot be mapped; drawing into RAM, nothing will be visible "
                        "(the app still runs and reads its frames back)", path);
        }
    }
    if (!ok || !fbdev_alloc8(&sdlop_fbdev.frame, &sdlop_fbdev.frame_size, sdlop_fbdev.scanout.length)) {
        /* release everything this call took: the mapping, the RAM scanout */
        fbdev_buffers_free();
        close(fd);
        sdlop_fbdev.fd = -1;
        return false;
    }

    /* refresh rate from the timings; console modes often report 0 pixclock */
    sdlop_fbdev.refresh_hz = 60;
    if (var.pixclock > 0) {
        const Uint32 htotal = var.left_margin + var.right_margin + var.xres + var.hsync_len;
        const Uint32 vtotal = var.upper_margin + var.lower_margin + var.yres + var.vsync_len;
        if (htotal > 0 && vtotal > 0) {
            const Uint64 pix_hz = 1000000000000ull / (Uint64)var.pixclock;
            const Uint64 hz = pix_hz / ((Uint64)htotal * (Uint64)vtotal);
            if (hz >= 1 && hz <= 240) {
                sdlop_fbdev.refresh_hz = (Uint32)hz;
            }
        }
    }
    return true;
}

static bool fbdev_open_ram(const char *dump_path, int w, int h)
{
    sdlop_fbdev.fd = -1;
    sdlop_fbdev.dump = true;
    SDL_strlcpy(sdlop_fbdev.dump_path, dump_path, sizeof(sdlop_fbdev.dump_path));
    sdlop_fbdev.scanout.w = w;
    sdlop_fbdev.scanout.h = h;
    sdlop_fbdev.scanout.pitch = (size_t)w * 4u;
    sdlop_fbdev.scanout.length = (size_t)w * 4u * (size_t)h;
    sdlop_fbdev.scanout.mapped = false;
    sdlop_fbdev.layout.bpp = 32;
    sdlop_fbdev.layout.bytes = 4;
    sdlop_fbdev.layout.r_off = 16;
    sdlop_fbdev.layout.r_len = 8;
    sdlop_fbdev.layout.g_off = 8;
    sdlop_fbdev.layout.g_len = 8;
    sdlop_fbdev.layout.b_off = 0;
    sdlop_fbdev.layout.b_len = 8;
    sdlop_fbdev.layout.native = true;
    sdlop_fbdev.refresh_hz = 60;
    if (!fbdev_alloc8(&sdlop_fbdev.ram, &sdlop_fbdev.ram_size, sdlop_fbdev.scanout.length) ||
        !fbdev_alloc8(&sdlop_fbdev.frame, &sdlop_fbdev.frame_size, sdlop_fbdev.scanout.length)) {
        fbdev_buffers_free();
        return false;
    }
    sdlop_fbdev.scanout.pixels = sdlop_fbdev.ram;
    return true;
}

/* ------------------------------------------------------------------ */
/* Driver entry points                                                */
/* ------------------------------------------------------------------ */

static bool fbdev_Init(SDLop_VideoDevice *device)
{
    (void)device;
    memset(&sdlop_fbdev, 0, sizeof(sdlop_fbdev));
    sdlop_fbdev.fd = -1;
    sdlop_fbdev.vt.fd = -1;
    sdlop_fbdev.vt.saved_kbmode = -1;
    sdlop_fbdev.vt.signal_fd = -1;
    sdlop_fbdev.cursor_enabled = fbdev_replace8("SDLOP_FBDEV_CURSOR", true);
    sdlop_fbdev.console_keys = fbdev_replace8("SDLOP_FBDEV_CONSOLE_KEYS", true);

    /* dump mode: SDLOP_FBDEV_DUMP=<file> keeps everything in RAM so CI (and
       any machine without a console framebuffer) can verify the scanout */
    const char *dump = SDL_GetHint("SDLOP_FBDEV_DUMP");
    if (dump && *dump) {
        int w = FBDEV_DEFAULT_W;
        int h = FBDEV_DEFAULT_H;
        const char *size = SDL_GetHint("SDLOP_FBDEV_SIZE");
        if (size && *size) {
            int pw = 0, ph = 0;
            if (SDL_sscanf(size, "%dx%d", &pw, &ph) == 2 && pw > 0 && ph > 0 &&
                pw <= FBDEV_MAX_DIM && ph <= FBDEV_MAX_DIM) {
                w = pw;
                h = ph;
            } else {
                fbdev_log("ignoring SDLOP_FBDEV_SIZE '%s'", size);
            }
        }
        if (!fbdev_open_ram(dump, w, h)) {
            return false;
        }
    } else {
        const char *path = SDL_GetHint("SDLOP_FBDEV_PATH");
        if (!path || !*path) {
            path = "/dev/fb0";
        }
        if (!fbdev_open_device(path)) {
            return false;
        }
    }

    sdlop_fbdev.display = SDLOP_AddDisplay(sdlop_fbdev.dump ? "fbdev-ram" : sdlop_fbdev.path,
                                     sdlop_fbdev.scanout.w, sdlop_fbdev.scanout.h,
                                     (int)sdlop_fbdev.refresh_hz * 1000,
                                     SDL_ORIENTATION_LANDSCAPE, NULL, sdlop.init_done);
    if (!sdlop_fbdev.display) {
        fbdev_buffers_free();
        if (sdlop_fbdev.fd >= 0) {
            close(sdlop_fbdev.fd);
            sdlop_fbdev.fd = -1;
        }
        return false;
    }

    /* Nothing is written to the scanout here: until the app presents, the
       card belongs to whoever was on the console, and the shadow already
       starts black. */
    fbdev_vt_setup();
    return true;
}

static void fbdev_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    fbdev_cursor_erase();
    if (sdlop_fbdev.display) {
        SDLOP_DelDisplay(sdlop_fbdev.display, false);
        sdlop_fbdev.display = 0;
    }
    fbdev_vt_shutdown();
    fbdev_buffers_free();
    if (sdlop_fbdev.fd >= 0) {
        close(sdlop_fbdev.fd);
        sdlop_fbdev.fd = -1;
    }
    sdlop_fbdev.shadow_live = false;
    memset(sdlop_fbdev.windows, 0, sizeof(sdlop_fbdev.windows));
    sdlop_fbdev.cursor = NULL;
    fbdev_cursor_release_image();
    sdlop_fbdev.cursor_rect = (SDL_Rect){ 0, 0, 0, 0 };
    sdlop_cursor_theme_quit();
    sdlop_fbdev.dump = false;
}

/* The console has a single mode: every window is the scanout. */
static void fbdev_snap_window(SDL_Window *window)
{
    if (!window) {
        return;
    }
    window->w = sdlop_fbdev.scanout.w;
    window->h = sdlop_fbdev.scanout.h;
    window->x = 0;
    window->y = 0;
}

static bool fbdev_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (!fbdev_record(window, true)) {
        return SDL_SetError("fbdev: too many windows");
    }
    fbdev_snap_window(window);
    return true;
}

static void fbdev_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    FBDEV_WindowRecord *rec = fbdev_record(window, false);
    if (rec) {
        memset(rec, 0, sizeof(*rec));
    }
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
}

static void fbdev_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    FBDEV_WindowRecord *rec = fbdev_record(window, true);
    if (rec) {
        rec->visible = true;
    }
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
    fbdev_refresh();
}

static void fbdev_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    FBDEV_WindowRecord *rec = fbdev_record(window, false);
    if (rec) {
        rec->visible = false;
    }
    window->flags &= ~(SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS);
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
}

static bool fbdev_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true;
}

static bool fbdev_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* the console mode is not negotiable: snap back and report the real size.
       The window surface always matches the scanout, so there is nothing to
       reallocate here. */
    fbdev_snap_window(window);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, window->w, window->h);
    return true;
}

static bool fbdev_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->x = 0;
    window->y = 0;
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_MOVED, 0, 0);
    return true;
}

static void fbdev_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window; /* nothing to minimize on a console */
}

static void fbdev_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window; /* always the full console */
}

static void fbdev_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static bool fbdev_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* the console is always fullscreen; report the transition so apps that
       wait for the event keep working */
    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_ENTER_FULLSCREEN, 0, 0);
    } else {
        SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN, 0, 0);
    }
    fbdev_snap_window(window);
    return true;
}

static void fbdev_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    fbdev_ShowWindow(device, window);
}

static void fbdev_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static bool fbdev_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    (void)window;
    (void)enabled; /* the console has no pointer device to lock */
    return true;
}

static void fbdev_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    (void)timeout_ms; /* the core owns waiting; blocking here would stall it */

    fbdev_vt_pump();
    SDLOP_KeyboardProcessRepeats();

    /* follow the pointer: the input layer owns the logical position, we only
       have to keep the drawn cursor under it. With no cursor object yet,
       SDL_CursorVisible() is the core's answer for "is the pointer shown". */
    const bool pointer_shown = sdlop_fbdev.cursor ? true : SDLOP_CursorVisible();
    const bool moved = sdlop.mouse_x != sdlop_fbdev.cursor_drawn_x || sdlop.mouse_y != sdlop_fbdev.cursor_drawn_y;
    if (pointer_shown && fbdev_console_visible() && (moved || SDL_RectEmpty(&sdlop_fbdev.cursor_rect))) {
        fbdev_cursor_erase();
        fbdev_cursor_draw();
        fbdev_present_dirty();
    }
}

static int fbdev_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    /* expose the VT signalfd so SDL_WaitEvent wakes on Ctrl+Alt+Fn */
    return sdlop_fbdev.vt.fd >= 0 ? sdlop_fbdev.vt.signal_fd : -1;
}

/* ---- software scanout ---- */

static bool fbdev_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    (void)window;
    /* Each window owns a RAM shadow. It never aliases scanout memory or
       another window's surface, even in the native 32-bit mode. */
    SDL_Surface *created = SDL_CreateSurface(sdlop_fbdev.scanout.w, sdlop_fbdev.scanout.h,
                                             SDL_PIXELFORMAT_XRGB8888);
    if (!created) {
        return false;
    }
    *surface = created;
    return true;
}

static bool fbdev_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    if (!fbdev_frame_ready()) {
        return SDL_SetError("fbdev: no scanout memory");
    }
    if (!window || !window->surface || !window->surface->pixels) {
        return SDL_SetError("fbdev: window surface is not the driver's");
    }
    sdlop_fbdev.shadow_live = true;

    /* While another VT is in front, framebuffer memory belongs to that VT's
       text console: presenting now would paint over it. Keep the pixels in the
       shadow and let the switch back repaint. */
    if (!fbdev_console_visible()) {
        return true;
    }

    /* Lift the old cursor in the private frame, publish the shadow, put the
       cursor back, then copy the whole dirty union to the card in one pass. */
    fbdev_cursor_erase();
    fbdev_repaint(window, rects, numrects);
    fbdev_cursor_draw();
    fbdev_present_dirty();
    fbdev_dump_frame();
    return true;
}

static void fbdev_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (!window || !window->surface) {
        return;
    }
    SDL_DestroySurface(window->surface);
    window->surface = NULL;
}

/* ---- SDL 3.4 window management: the console has no window manager ---- */

static void fbdev_WindowNoop(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void fbdev_WindowNoopBool(SDLop_VideoDevice *device, SDL_Window *window, bool on)
{
    (void)device;
    (void)window;
    (void)on;
}

static bool fbdev_WindowOkBool(SDLop_VideoDevice *device, SDL_Window *window, bool on)
{
    (void)device;
    (void)window;
    (void)on;
    return true;
}

static bool fbdev_GetWindowBordersSize(SDLop_VideoDevice *device, SDL_Window *window, int *top, int *left, int *bottom, int *right)
{
    (void)device;
    (void)window;
    if (top) {
        *top = 0;
    }
    if (left) {
        *left = 0;
    }
    if (bottom) {
        *bottom = 0;
    }
    if (right) {
        *right = 0;
    }
    return true;
}

static bool fbdev_SetWindowOpacity(SDLop_VideoDevice *device, SDL_Window *window, float opacity)
{
    (void)device;
    (void)window;
    (void)opacity;
    return true;
}

static bool fbdev_SetWindowParent(SDLop_VideoDevice *device, SDL_Window *window, SDL_Window *parent)
{
    (void)device;
    (void)window;
    (void)parent;
    return SDL_Unsupported();
}

static bool fbdev_SetWindowIcon(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *icon)
{
    (void)device;
    (void)window;
    (void)icon;
    return true;
}

static bool fbdev_SetWindowMouseRect(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true;
}

static bool fbdev_FlashWindow(SDLop_VideoDevice *device, SDL_Window *window, SDL_FlashOperation operation)
{
    (void)device;
    (void)window;
    (void)operation;
    return true;
}

static bool fbdev_SetWindowFramebufferVSync(SDLop_VideoDevice *device, SDL_Window *window, int vsync)
{
    (void)device;
    (void)window;
    (void)vsync;
    return true; /* presenting is a memory copy; there is nothing to sync to */
}

static bool fbdev_GetWindowFramebufferVSync(SDLop_VideoDevice *device, SDL_Window *window, int *vsync)
{
    (void)device;
    (void)window;
    if (vsync) {
        *vsync = 0;
    }
    return true;
}

static bool fbdev_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    /* nothing to upload: the cursor is composited in software at present */
    return cursor != NULL;
}

static void fbdev_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    if (sdlop_fbdev.cursor == cursor) {
        fbdev_cursor_erase();
        sdlop_fbdev.cursor = NULL;
        fbdev_cursor_release_image();
        fbdev_present_dirty();
    }
}

static bool fbdev_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    fbdev_cursor_erase();
    fbdev_cursor_set_image(cursor);
    sdlop_fbdev.cursor = cursor; /* NULL hides */
    if (cursor) {
        fbdev_cursor_draw();
    }
    fbdev_present_dirty();
    return true;
}

static bool fbdev_WarpMouse(SDLop_VideoDevice *device, SDL_Window *window, float x, float y)
{
    (void)device;
    (void)window;
    (void)x;
    (void)y;
    /* the core makes the motion event and updates the logical position; the
       cursor follows on the next pump/present. Claiming the warp would mean
       writing core mouse state from here. */
    return false;
}

SDLop_VideoDevice SDLop_fbdev_device = {
    "fbdev",
    fbdev_Init,
    fbdev_Quit,
    fbdev_CreateWindow,
    fbdev_DestroyWindow,
    fbdev_ShowWindow,
    fbdev_HideWindow,
    fbdev_SetWindowTitle,
    fbdev_SetWindowSize,
    fbdev_SetWindowPosition,
    fbdev_MinimizeWindow,
    fbdev_MaximizeWindow,
    fbdev_RestoreWindow,
    fbdev_SetWindowFullscreen,
    fbdev_RaiseWindow,
    fbdev_SetWindowClearColor,
    fbdev_SetWindowRelativeMouseMode,
    fbdev_PumpEvents,
    fbdev_GetEventFD,
    fbdev_CreateWindowFramebuffer,
    fbdev_UpdateWindowFramebuffer,
    fbdev_DestroyWindowFramebuffer,
    NULL, /* GL_CreateContext: the console has no GL present path */
    NULL, /* GL_MakeCurrent */
    NULL, /* GL_SwapBuffers */
    NULL, /* GL_DeleteContext */
    NULL, /* GL_GetProcAddress */
    NULL, /* GL_SetSwapInterval */
    NULL, /* GL_GetSwapInterval */
    NULL, /* GL_GetAttribute */
    NULL, /* Vulkan_CreateSurface */
    NULL, /* Vulkan_GetInstanceExtensions: not supported */
    /* optional hooks */
    .Vulkan_GetPresentationSupport = NULL,
    .supports_popups = false,
    .SetWindowMinimumSize = fbdev_WindowNoop,
    .SetWindowMaximumSize = fbdev_WindowNoop,
    .SetWindowAspectRatio = fbdev_WindowNoop,
    .GetWindowBordersSize = fbdev_GetWindowBordersSize,
    .SetWindowOpacity = fbdev_SetWindowOpacity,
    .SetWindowParent = fbdev_SetWindowParent,
    .SetWindowModal = fbdev_WindowOkBool,
    .SetWindowBordered = fbdev_WindowNoopBool,
    .SetWindowResizable = fbdev_WindowNoopBool,
    .SetWindowAlwaysOnTop = fbdev_WindowNoopBool,
    .SetWindowIcon = fbdev_SetWindowIcon,
    .SetWindowMouseGrab = fbdev_WindowOkBool,
    .SetWindowKeyboardGrab = fbdev_WindowOkBool,
    .SetWindowMouseRect = fbdev_SetWindowMouseRect,
    .FlashWindow = fbdev_FlashWindow,
    .SetWindowFocusable = fbdev_WindowOkBool,
    .SetWindowFramebufferVSync = fbdev_SetWindowFramebufferVSync,
    .GetWindowFramebufferVSync = fbdev_GetWindowFramebufferVSync,
    .CreateCursor = fbdev_CreateCursor,
    .FreeCursor = fbdev_FreeCursor,
    .ShowCursor = fbdev_ShowCursor,
    .WarpMouse = fbdev_WarpMouse,
};

#endif /* __linux__ */
