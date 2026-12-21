/* SDLop - fbdev pixel packing and painting. Split from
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
/* Pixel packing                                                       */
/* ------------------------------------------------------------------ */

Uint32 fbdev_pack(const FBDEV_PixelLayout *l, Uint32 xrgb)
{
    const Uint32 r = (xrgb >> 16) & 0xFF;
    const Uint32 g = (xrgb >> 8) & 0xFF;
    const Uint32 b = xrgb & 0xFF;
    Uint32 out = 0;

    if (l->r_len) {
        out |= (r >> (8 - l->r_len)) << l->r_off;
    }
    if (l->g_len) {
        out |= (g >> (8 - l->g_len)) << l->g_off;
    }
    if (l->b_len) {
        out |= (b >> (8 - l->b_len)) << l->b_off;
    }
    return out;
}

Uint32 fbdev_unpack(const FBDEV_PixelLayout *l, Uint32 raw)
{
    Uint32 out = 0;

    if (l->r_len) {
        const Uint32 mask = (1u << l->r_len) - 1u;
        out |= (((raw >> l->r_off) & mask) * 255u / mask) << 16;
    }
    if (l->g_len) {
        const Uint32 mask = (1u << l->g_len) - 1u;
        out |= (((raw >> l->g_off) & mask) * 255u / mask) << 8;
    }
    if (l->b_len) {
        const Uint32 mask = (1u << l->b_len) - 1u;
        out |= ((raw >> l->b_off) & mask) * 255u / mask;
    }
    return out;
}

Uint32 fbdev_load(const FBDEV_PixelLayout *l, const Uint8 *p)
{
    switch (l->bytes) {
    case 2: {
        Uint16 v = 0;
        memcpy(&v, p, sizeof(v));
        return v;
    }
    case 3:
        return (Uint32)p[0] | ((Uint32)p[1] << 8) | ((Uint32)p[2] << 16);
    default: {
        Uint32 v = 0;
        memcpy(&v, p, sizeof(v));
        return v;
    }
    }
}

void fbdev_store(const FBDEV_PixelLayout *l, Uint8 *p, Uint32 packed)
{
    switch (l->bytes) {
    case 2: {
        const Uint16 v = (Uint16)packed;
        memcpy(p, &v, sizeof(v));
        break;
    }
    case 3:
        p[0] = (Uint8)(packed & 0xFF);
        p[1] = (Uint8)((packed >> 8) & 0xFF);
        p[2] = (Uint8)((packed >> 16) & 0xFF);
        break;
    default: {
        const Uint32 v = packed;
        memcpy(p, &v, sizeof(v));
        break;
    }
    }
}

/* ------------------------------------------------------------------ */
/* Painting                                                            */
/* ------------------------------------------------------------------ */

SDL_Rect fbdev_clip(SDL_Rect rect)
{
    /* coordinates are window/shadow space; the scanout starts at the pan */
    const SDL_Rect bounds = { 0, 0, fbdev.scanout.w, fbdev.scanout.h };
    SDL_Rect out = { 0, 0, 0, 0 };

    if (!SDL_GetRectIntersection(&rect, &bounds, &out)) {
        return (SDL_Rect){ 0, 0, 0, 0 };
    }
    return out;
}

bool fbdev_console_visible(void);

bool fbdev_frame_ready(void)
{
    return fbdev_scanout_ready() && fbdev.frame != NULL;
}

/* Track the smallest rectangle that has to be copied to the card. Keeping
 * the cursor erase and redraw in this union is what stops the pointer from
 * flickering: the scanout never sees the frame with the cursor missing. */
void fbdev_dirty_add(SDL_Rect rect)
{
    rect = fbdev_clip(rect);
    if (rect.w <= 0 || rect.h <= 0) {
        return;
    }
    if (!fbdev.dirty_live) {
        fbdev.dirty = rect;
        fbdev.dirty_live = true;
        return;
    }
    const int left = SDL_min(fbdev.dirty.x, rect.x);
    const int top = SDL_min(fbdev.dirty.y, rect.y);
    const int right = SDL_max(fbdev.dirty.x + fbdev.dirty.w, rect.x + rect.w);
    const int bottom = SDL_max(fbdev.dirty.y + fbdev.dirty.h, rect.y + rect.h);
    fbdev.dirty = (SDL_Rect){ left, top, right - left, bottom - top };
}

/* Wait for vertical blank before touching the card. Not every fbdev driver
 * implements FBIO_WAITFORVSYNC, and a failure must never stop presentation. */
void fbdev_wait_vsync(void)
{
    if (fbdev.fd < 0 || !fbdev_console_visible()) {
        return;
    }
    if (fbdev.vsync_tried && !fbdev.vsync_supported) {
        return;
    }
    int crt = 0;
    fbdev.vsync_tried = true;
    if (ioctl(fbdev.fd, FBIO_WAITFORVSYNC, &crt) == 0) {
        fbdev.vsync_supported = true;
    }
}

/* Copy a rectangle of the private, fully composited frame to the scanout. */
void fbdev_present(SDL_Rect rect)
{
    if (!fbdev_frame_ready()) {
        return;
    }
    rect = fbdev_clip(rect);
    if (rect.w <= 0 || rect.h <= 0) {
        return;
    }

    fbdev_wait_vsync();

    const FBDEV_PixelLayout *l = &fbdev.layout;
    const size_t pitch = fbdev.scanout.pitch;
    const size_t row_bytes = (size_t)rect.w * (size_t)l->bytes;
    for (int y = 0; y < rect.h; y++) {
        const size_t offset = (size_t)(fbdev.pan_y + rect.y + y) * pitch +
                              (size_t)(fbdev.pan_x + rect.x) * (size_t)l->bytes;
        memcpy(fbdev.scanout.pixels + offset, fbdev.frame + offset, row_bytes);
    }
}

void fbdev_present_dirty(void)
{
    if (!fbdev.dirty_live) {
        return;
    }
    fbdev_present(fbdev.dirty);
    fbdev.dirty = (SDL_Rect){ 0, 0, 0, 0 };
    fbdev.dirty_live = false;
}

/* Copy a rectangle of the window surface into the composited frame. */
void fbdev_blit(SDL_Surface *surface, SDL_Rect rect)
{
    if (!surface || !surface->pixels || !fbdev_frame_ready()) {
        return;
    }
    rect = fbdev_clip(rect);
    if (rect.w <= 0 || rect.h <= 0) {
        return;
    }

    const FBDEV_PixelLayout *l = &fbdev.layout;
    const size_t src_pitch = (size_t)surface->pitch;
    const size_t dst_pitch = fbdev.scanout.pitch;

    for (int y = 0; y < rect.h; y++) {
        const Uint8 *src_row = (const Uint8 *)surface->pixels +
                               (size_t)(rect.y + y) * src_pitch + (size_t)rect.x * 4u;
        Uint8 *dst_row = fbdev.frame + (size_t)(fbdev.pan_y + rect.y + y) * dst_pitch +
                         (size_t)(fbdev.pan_x + rect.x) * (size_t)l->bytes;
        if (l->native) {
            memcpy(dst_row, src_row, (size_t)rect.w * 4u);
            continue;
        }
        for (int x = 0; x < rect.w; x++) {
            Uint32 px = 0;
            memcpy(&px, src_row + (size_t)x * 4u, sizeof(px));
            fbdev_store(l, dst_row + (size_t)x * (size_t)l->bytes, fbdev_pack(l, px));
        }
    }
    fbdev_dirty_add(rect);
}

void fbdev_fill(SDL_Rect rect, Uint32 xrgb)
{
    rect = fbdev_clip(rect);
    if (rect.w <= 0 || rect.h <= 0 || !fbdev_frame_ready()) {
        return;
    }
    const FBDEV_PixelLayout *l = &fbdev.layout;
    const Uint32 packed = fbdev_pack(l, xrgb);
    for (int y = 0; y < rect.h; y++) {
        Uint8 *row = fbdev.frame + (size_t)(fbdev.pan_y + rect.y + y) * fbdev.scanout.pitch +
                     (size_t)(fbdev.pan_x + rect.x) * (size_t)l->bytes;
        for (int x = 0; x < rect.w; x++) {
            fbdev_store(l, row + (size_t)x * (size_t)l->bytes, packed);
        }
    }
    fbdev_dirty_add(rect);
}

FBDEV_WindowRecord *fbdev_record(SDL_Window *window, bool create)
{
    if (!window) {
        return NULL;
    }
    for (int i = 0; i < FBDEV_MAX_WINDOWS; i++) {
        if (fbdev.windows[i].window == window) {
            return &fbdev.windows[i];
        }
    }
    if (!create) {
        return NULL;
    }
    for (int i = 0; i < FBDEV_MAX_WINDOWS; i++) {
        if (!fbdev.windows[i].window) {
            fbdev.windows[i].window = window;
            fbdev.windows[i].visible = false;
            return &fbdev.windows[i];
        }
    }
    return NULL;
}

/* The window whose surface is on screen: pointer focus first, then keyboard
   focus, then the first visible window with a surface. */
SDL_Window *fbdev_onscreen_window(void)
{
    SDL_Window *focus[2] = { sdlop.mouse_focus, sdlop.keyboard_focus };

    for (int i = 0; i < 2; i++) {
        FBDEV_WindowRecord *rec = fbdev_record(focus[i], false);
        if (rec && rec->visible && focus[i]->surface) {
            return focus[i];
        }
    }
    for (int i = 0; i < FBDEV_MAX_WINDOWS; i++) {
        SDL_Window *w = fbdev.windows[i].window;
        if (w && fbdev.windows[i].visible && w->surface) {
            return w;
        }
    }
    return NULL;
}

bool fbdev_console_visible(void);

/* Put window content on screen (black when there is no window/surface). */
void fbdev_repaint(SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    if (!fbdev_scanout_ready() || !fbdev_console_visible()) {
        return;
    }
    if (!window || !window->surface) {
        fbdev_fill((SDL_Rect){ 0, 0, fbdev.scanout.w, fbdev.scanout.h }, 0x000000);
        return;
    }
    if (rects && numrects > 0) {
        for (int i = 0; i < numrects; i++) {
            fbdev_blit(window->surface, rects[i]);
        }
        return;
    }
    fbdev_blit(window->surface, (SDL_Rect){ 0, 0, fbdev.scanout.w, fbdev.scanout.h });
}

/* ---- software cursor ---- */

bool fbdev_console_visible(void)
{
    /* An explicit no-takeover request permits direct framebuffer writes.
       Refusing an already-owned VT is different: keep frames in RAM. */
    return !fbdev.vt.refused && (fbdev.vt.fd < 0 || fbdev.vt.active);
}

void fbdev_cursor_erase(void)
{
    if (SDL_RectEmpty(&fbdev.cursor_rect)) {
        return;
    }
    /* restore the covered pixels from the window surface: the scanout is a
       pure function of that surface, so nothing may go stale */
    fbdev_repaint(fbdev_onscreen_window(), &fbdev.cursor_rect, 1);
    fbdev.cursor_rect = (SDL_Rect){ 0, 0, 0, 0 };
}

void fbdev_cursor_release_image(void)
{
    SDL_free(fbdev.cursor_image_owned);
    fbdev.cursor_image_owned = NULL;
    fbdev.cursor_image = NULL;
    fbdev.cursor_image_ready = false;
    fbdev.cursor_w = 0;
    fbdev.cursor_h = 0;
    fbdev.cursor_hot_x = 0;
    fbdev.cursor_hot_y = 0;
}

/* Resolve the pointer to the same premultiplied ARGB8888 bitmap KMSDRM uses.
 * System cursors come from the shared XCursor theme; color cursors go through
 * the shared premultiply helper. That keeps size, hotspot and alpha identical
 * between the two console drivers. */
void fbdev_cursor_set_image(SDL_Cursor *cursor)
{
    fbdev_cursor_release_image();
    if (!cursor) {
        return;
    }

    if (cursor->surface) {
        struct sdlop_cursor_bitmap bm;
        uint32_t *owned = NULL;
        if (!sdlop_cursor_bitmap_from_surface(cursor->surface, cursor->hot_x, cursor->hot_y,
                                              &bm, &owned)) {
            return;
        }
        fbdev.cursor_image_owned = owned;
        fbdev.cursor_image = bm.pixels;
        fbdev.cursor_w = bm.w;
        fbdev.cursor_h = bm.h;
        fbdev.cursor_hot_x = bm.hot_x;
        fbdev.cursor_hot_y = bm.hot_y;
        fbdev.cursor_image_ready = true;
        return;
    }

    const struct sdlop_cursor_bitmap *bm =
        sdlop_system_cursor_bitmap_fit(cursor->system_id, fbdev.scanout.w, fbdev.scanout.h);
    if (!bm) {
        return;
    }
    fbdev.cursor_image = bm->pixels;
    fbdev.cursor_w = bm->w;
    fbdev.cursor_h = bm->h;
    fbdev.cursor_hot_x = bm->hot_x;
    fbdev.cursor_hot_y = bm->hot_y;
    fbdev.cursor_image_ready = true;
}

void fbdev_cursor_draw(void)
{
    /* NULL means "hidden" to ShowCursor: that is the only signal we act on,
       and SDL_CursorVisible() is the core's own flag */
    if (!fbdev.cursor_enabled || !fbdev.shadow_live || !fbdev_frame_ready() ||
        !fbdev_console_visible()) {
        return;
    }
    if (!fbdev.cursor && !SDLOP_CursorVisible()) {
        return; /* SDL_HideCursor() with no cursor object installed */
    }

    int w, h, hot_x, hot_y;
    const uint32_t *pixels;
    if (fbdev.cursor_image_ready && fbdev.cursor_image) {
        w = fbdev.cursor_w;
        h = fbdev.cursor_h;
        hot_x = fbdev.cursor_hot_x;
        hot_y = fbdev.cursor_hot_y;
        pixels = fbdev.cursor_image;
    } else {
        /* No cursor object yet, but the core still reports a visible pointer:
           use the same default bitmap as KMSDRM. */
        const struct sdlop_cursor_bitmap *bm =
            sdlop_system_cursor_bitmap_fit(SDL_SYSTEM_CURSOR_DEFAULT,
                                           fbdev.scanout.w, fbdev.scanout.h);
        if (!bm) {
            return;
        }
        w = bm->w;
        h = bm->h;
        hot_x = bm->hot_x;
        hot_y = bm->hot_y;
        pixels = bm->pixels;
    }
    if (w <= 0 || h <= 0 || w > fbdev.scanout.w || h > fbdev.scanout.h) {
        return;
    }

    const int x = SDL_clamp((int)sdlop.mouse_x - hot_x, 0, fbdev.scanout.w - w);
    const int y = SDL_clamp((int)sdlop.mouse_y - hot_y, 0, fbdev.scanout.h - h);
    const FBDEV_PixelLayout *l = &fbdev.layout;

    for (int row = 0; row < h; row++) {
        const uint32_t *src = pixels + (size_t)row * (size_t)w;
        Uint8 *dst = fbdev.frame + (size_t)(fbdev.pan_y + y + row) * fbdev.scanout.pitch +
                     (size_t)(fbdev.pan_x + x) * (size_t)l->bytes;
        for (int col = 0; col < w; col++) {
            const uint32_t s = src[col];
            const Uint32 a = (s >> 24) & 0xFFu;
            if (a == 0) {
                continue;
            }
            Uint8 *out = dst + (size_t)col * (size_t)l->bytes;
            Uint32 value = s & 0x00FFFFFFu; /* already premultiplied */
            if (a != 0xFFu) {
                const Uint32 under = fbdev_unpack(l, fbdev_load(l, out));
                const Uint32 inv = 255u - a;
                const Uint32 r = (((under >> 16) & 0xFFu) * inv) / 255u + ((value >> 16) & 0xFFu);
                const Uint32 g = (((under >> 8) & 0xFFu) * inv) / 255u + ((value >> 8) & 0xFFu);
                const Uint32 b = ((under & 0xFFu) * inv) / 255u + (value & 0xFFu);
                value = (r << 16) | (g << 8) | b;
            }
            fbdev_store(l, out, fbdev_pack(l, value));
        }
    }
    fbdev.cursor_rect = (SDL_Rect){ x, y, w, h };
    fbdev.cursor_drawn_x = sdlop.mouse_x;
    fbdev.cursor_drawn_y = sdlop.mouse_y;
    fbdev_dirty_add(fbdev.cursor_rect);
}

/* Write the scanout as binary PPM (P6). Image IO is not linked into SDLop, so
   the encoder lives here; the dump path is a test affordance. */
void fbdev_dump_frame(void)
{
    if (!fbdev.dump || !fbdev.dump_path[0] || !fbdev_scanout_ready()) {
        return;
    }
    FILE *f = fopen(fbdev.dump_path, "wb");
    if (!f) {
        fbdev_log("cannot write %s: %s", fbdev.dump_path, strerror(errno));
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", fbdev.scanout.w, fbdev.scanout.h);
    for (int y = 0; y < fbdev.scanout.h; y++) {
        const Uint8 *row = fbdev.scanout.pixels +
                           (size_t)(fbdev.pan_y + y) * fbdev.scanout.pitch +
                           (size_t)fbdev.pan_x * fbdev.layout.bytes;
        for (int x = 0; x < fbdev.scanout.w; x++) {
            const Uint32 xrgb = fbdev_unpack(&fbdev.layout,
                                             fbdev_load(&fbdev.layout, row + (size_t)x * (size_t)fbdev.layout.bytes));
            const Uint8 rgb[3] = { (Uint8)((xrgb >> 16) & 0xFF), (Uint8)((xrgb >> 8) & 0xFF), (Uint8)(xrgb & 0xFF) };
            if (fwrite(rgb, 1, sizeof(rgb), f) != sizeof(rgb)) {
                fbdev_log("short write to %s", fbdev.dump_path);
                fclose(f);
                return;
            }
        }
    }
    fclose(f);
    fbdev.dump_frames++;
}

/* Repaint everything from the window surface, cursor on top. Used on show,
   after a VT switch back, and once at init. */
void fbdev_refresh(void)
{
    if (!fbdev.shadow_live) {
        return; /* nothing drawn yet: do not put black over the console */
    }
    fbdev_cursor_erase();
    fbdev_repaint(fbdev_onscreen_window(), NULL, 0);
    fbdev_cursor_draw();
    fbdev_present_dirty();
    fbdev_dump_frame();
}

#endif /* __linux__ */
