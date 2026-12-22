/* SDLop - X11 software framebuffer (MIT-SHM buffer, xcb_put_image
   fallback) and the driver's window-framebuffer vtable entries,
   split from sdlop_x11.c (SDL3 layout: SDL_x11framebuffer.c).
   Zlib license, see LICENSE. */

#include "sdlop_x11_internal.h"

/* ------------------------------------------------------------------ */
/* software framebuffer (MIT-SHM, xcb_put_image fallback)              */
/* ------------------------------------------------------------------ */

 void x11_fb_free(X11WindowData *wd)
{
    if (!wd->pixels) {
        return;
    }
    if (wd->fb_shm) {
        X11_xcb_shm_detach(sdlop_x11.conn, wd->shm_seg);
        x11_sync(); /* the server must let go before we unmap */
        shmdt(wd->pixels);
    } else {
        free(wd->pixels);
    }
    wd->pixels = NULL;
    wd->fb_shm = false;
    wd->fb_w = wd->fb_h = 0;
    wd->fb_cap = 0;
}

 void x11_fb_fill_clear(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    uint32_t color = ((uint32_t)window->clear_r << 16) | ((uint32_t)window->clear_g << 8) | window->clear_b;
    if (wd->depth == 32) {
        /* SDL_WINDOW_TRANSPARENT: fully transparent unless a colour was set */
        color = wd->clear_explicit ? (color | 0xff000000u) : 0;
    }
    size_t n = (size_t)wd->fb_w * (size_t)wd->fb_h;
    for (size_t i = 0; i < n; i++) {
        wd->pixels[i] = color;
    }
}

/* the software framebuffer at w x h, cleared. Memory is kept when the new
 * size fits (new memory, with 25% headroom, only for growth beyond it or
 * after shrinking to less than a quarter), so resizing costs no SHM
 * attach/detach round trips most of the time. An existing window surface
 * is pointed at the result in place. */
static bool fb_alloc(SDL_Window *window, int w, int h)
{
    X11WindowData *wd = x11_wdata(window);
    if (wd->pixels && wd->fb_w == w && wd->fb_h == h) {
        return true;
    }
    size_t need, size;
    if (!SDL_size_mul_check_overflow((size_t)w, (size_t)h, &need) ||
        !SDL_size_mul_check_overflow(need, 4, &need) ||
        !SDL_size_add_check_overflow(need, need / 4, &size)) {
        return SDL_SetError("SDLop x11: framebuffer size overflow");
    }
    if (wd->pixels && wd->fb_cap >= need && wd->fb_cap / 4 <= need) {
        wd->fb_w = w;
        wd->fb_h = h;
        x11_fb_fill_clear(window);
        if (window->surface) {
            SDLOP_SetSurfacePixels(window->surface, wd->pixels, w, h, w * 4);
        }
        return true;
    }
    x11_fb_free(wd);

    if (sdlop_x11.has_shm) {
        int shmid = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
        if (shmid >= 0) {
            void *addr = shmat(shmid, NULL, 0);
            if (addr != (void *)-1) {
                xcb_shm_seg_t seg = X11_xcb_generate_id(sdlop_x11.conn);
                xcb_generic_error_t *err =
                    X11_xcb_request_check(sdlop_x11.conn, X11_xcb_shm_attach_checked(sdlop_x11.conn, seg, (uint32_t)shmid, 0));
                if (!err) {
                    wd->pixels = (uint32_t *)addr;
                    wd->fb_shm = true;
                    wd->shm_seg = seg;
                } else {
                    /* e.g. remote display: SHM can never work, stop trying */
                    free(err);
                    shmdt(addr);
                    sdlop_x11.has_shm = false;
                    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO, "SDLop x11: MIT-SHM attach failed, using xcb_put_image");
                }
            }
            /* segment lives on until the last detach */
            shmctl(shmid, IPC_RMID, NULL);
        } else {
            sdlop_x11.has_shm = false;
        }
    }
    if (!wd->pixels) {
        wd->pixels = (uint32_t *)malloc(size);
        if (!wd->pixels) {
            return SDL_OutOfMemory();
        }
    }
    wd->fb_w = w;
    wd->fb_h = h;
    wd->fb_cap = size;
    x11_fb_fill_clear(window);

    /* SDLop: an existing window surface stays valid across resizes */
    if (window->surface) {
        SDLOP_SetSurfacePixels(window->surface, wd->pixels, w, h, w * 4);
    }
    return true;
}

 void x11_fb_put(X11WindowData *wd, int x, int y, int w, int h)
{
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > wd->fb_w) {
        w = wd->fb_w - x;
    }
    if (y + h > wd->fb_h) {
        h = wd->fb_h - y;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    if (wd->fb_shm) {
        X11_xcb_shm_put_image(sdlop_x11.conn, wd->xid, wd->gc, (uint16_t)wd->fb_w, (uint16_t)wd->fb_h,
                              (int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h, (int16_t)x, (int16_t)y,
                              wd->depth, XCB_IMAGE_FORMAT_Z_PIXMAP, 0, wd->shm_seg, 0);
        return;
    }
    /* full-width row bands that fit the maximum request size */
    size_t stride = (size_t)wd->fb_w * 4;
    int rows = (int)((sdlop_x11.max_request_bytes - 64) / stride);
    if (rows < 1) {
        rows = 1;
    }
    for (int row = y; row < y + h; row += rows) {
        int n = SDL_min(rows, y + h - row);
        X11_xcb_put_image(sdlop_x11.conn, XCB_IMAGE_FORMAT_Z_PIXMAP, wd->xid, wd->gc, (uint16_t)wd->fb_w,
                          (uint16_t)n, 0, (int16_t)row, 0, wd->depth, (uint32_t)(stride * (size_t)n),
                          (const uint8_t *)(wd->pixels + (size_t)row * (size_t)wd->fb_w));
    }
}

/* _NET_WM_SYNC_REQUEST: after the first frame drawn for the configure
 * that followed the request, set the counter to the requested value so
 * the WM knows the client caught up (stock X11_HandlePresent) */
void SDLOP_X11_HandlePresent(SDL_Window *window)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !wd->sync_counter || wd->sync_state != SYNC_CONFIGURED) {
        return;
    }
    X11_xcb_sync_set_counter(sdlop_x11.conn, wd->sync_counter, wd->sync_value);
    wd->sync_state = SYNC_IDLE;
    x11_flush();
}

 void x11_fb_present(SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd->pixels || wd->gl_active) {
        return;
    }
    if (rects && numrects > 0) {
        for (int i = 0; i < numrects; i++) {
            x11_fb_put(wd, rects[i].x, rects[i].y, rects[i].w, rects[i].h);
        }
    } else {
        x11_fb_put(wd, 0, 0, wd->fb_w, wd->fb_h);
    }
    SDLOP_X11_HandlePresent(window);
    if (wd->fb_shm) {
        /* the server reads SHM asynchronously; don't let the app scribble
         * over pixels that are still being copied (SDL3 does XSync too) */
        x11_sync();
    } else {
        x11_flush();
    }
}

 bool x11_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    if (!sdlop_x11.fb_format_ok) {
        return SDL_SetError("X11 visual is not 24-bit TrueColor XRGB; no window surface");
    }
    if (!fb_alloc(window, window->w, window->h)) {
        return false;
    }
    /* ARGB visual: the compositor takes the alpha channel (premultiplied) */
    const SDL_PixelFormat fmt = wd->depth == 32 ? SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_XRGB8888;
    SDL_Surface *s = SDL_CreateSurfaceFrom(wd->fb_w, wd->fb_h, fmt, wd->pixels, wd->fb_w * 4);
    if (!s) {
        return false;
    }
    *surface = s;
    return true;
}

 bool x11_ResizeWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *surface)
{
    (void)device;
    (void)surface; /* == window->surface, updated by fb_alloc */
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !wd->pixels || window->w <= 0 || window->h <= 0 ||
        (wd->fb_w == window->w && wd->fb_h == window->h)) {
        return true;
    }
    return fb_alloc(window, window->w, window->h);
}

 bool x11_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !wd->pixels || wd->gl_active) {
        return SDL_SetError("Window surface is not presentable");
    }
    x11_fb_present(window, rects, numrects);
    return true;
}

 void x11_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    /* the surface wraps wd->pixels; those stay until resize/destroy */
    if (window->surface) {
        SDL_DestroySurface(window->surface);
        window->surface = NULL;
    }
}

