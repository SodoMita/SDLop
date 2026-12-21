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

FBDEV_State fbdev;

/* set by the signal handlers when no signalfd could be created */
volatile sig_atomic_t fbdev_vt_rel_pending;
volatile sig_atomic_t fbdev_vt_acq_pending;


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
    return fbdev.scanout.pixels != NULL;
}

void fbdev_scanout_free(void)
{
    if (fbdev.scanout.mapped && fbdev.scanout.pixels) {
        munmap(fbdev.scanout.pixels, fbdev.scanout.length);
    }
    fbdev.scanout.pixels = NULL;
    fbdev.scanout.mapped = false;
}

void fbdev_buffers_free(void)
{
    fbdev_scanout_free();
    free(fbdev.ram);
    fbdev.ram = NULL;
    fbdev.ram_size = 0;
    free(fbdev.frame);
    fbdev.frame = NULL;
    fbdev.frame_size = 0;
    fbdev.dirty = (SDL_Rect){ 0, 0, 0, 0 };
    fbdev.dirty_live = false;
}


/* ------------------------------------------------------------------ */
/* Driver entry points                                                */
/* ------------------------------------------------------------------ */

static bool fbdev_Init(SDLop_VideoDevice *device)
{
    (void)device;
    memset(&fbdev, 0, sizeof(fbdev));
    fbdev.fd = -1;
    fbdev.vt.fd = -1;
    fbdev.vt.saved_kbmode = -1;
    fbdev.vt.signal_fd = -1;
    fbdev.cursor_enabled = fbdev_replace8("SDLOP_FBDEV_CURSOR", true);
    fbdev.console_keys = fbdev_replace8("SDLOP_FBDEV_CONSOLE_KEYS", true);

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

    fbdev.display = SDLOP_AddDisplay(fbdev.dump ? "fbdev-ram" : fbdev.path,
                                     fbdev.scanout.w, fbdev.scanout.h,
                                     (int)fbdev.refresh_hz * 1000,
                                     SDL_ORIENTATION_LANDSCAPE, NULL, sdlop.init_done);
    if (!fbdev.display) {
        fbdev_buffers_free();
        if (fbdev.fd >= 0) {
            close(fbdev.fd);
            fbdev.fd = -1;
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
    if (fbdev.display) {
        SDLOP_DelDisplay(fbdev.display, false);
        fbdev.display = 0;
    }
    fbdev_vt_shutdown();
    fbdev_buffers_free();
    if (fbdev.fd >= 0) {
        close(fbdev.fd);
        fbdev.fd = -1;
    }
    fbdev.shadow_live = false;
    memset(fbdev.windows, 0, sizeof(fbdev.windows));
    fbdev.cursor = NULL;
    fbdev_cursor_release_image();
    fbdev.cursor_rect = (SDL_Rect){ 0, 0, 0, 0 };
    sdlop_cursor_theme_quit();
    fbdev.dump = false;
}

/* The console has a single mode: every window is the scanout. */
static void fbdev_snap_window(SDL_Window *window)
{
    if (!window) {
        return;
    }
    window->w = fbdev.scanout.w;
    window->h = fbdev.scanout.h;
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
    const bool pointer_shown = fbdev.cursor ? true : SDLOP_CursorVisible();
    const bool moved = sdlop.mouse_x != fbdev.cursor_drawn_x || sdlop.mouse_y != fbdev.cursor_drawn_y;
    if (pointer_shown && fbdev_console_visible() && (moved || SDL_RectEmpty(&fbdev.cursor_rect))) {
        fbdev_cursor_erase();
        fbdev_cursor_draw();
        fbdev_present_dirty();
    }
}

static int fbdev_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    /* expose the VT signalfd so SDL_WaitEvent wakes on Ctrl+Alt+Fn */
    return fbdev.vt.fd >= 0 ? fbdev.vt.signal_fd : -1;
}

/* ---- software scanout ---- */

static bool fbdev_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    (void)window;
    /* Each window owns a RAM shadow. It never aliases scanout memory or
       another window's surface, even in the native 32-bit mode. */
    SDL_Surface *created = SDL_CreateSurface(fbdev.scanout.w, fbdev.scanout.h,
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
    fbdev.shadow_live = true;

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
    if (fbdev.cursor == cursor) {
        fbdev_cursor_erase();
        fbdev.cursor = NULL;
        fbdev_cursor_release_image();
        fbdev_present_dirty();
    }
}

static bool fbdev_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    fbdev_cursor_erase();
    fbdev_cursor_set_image(cursor);
    fbdev.cursor = cursor; /* NULL hides */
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
