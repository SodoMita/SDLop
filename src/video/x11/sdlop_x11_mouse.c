/* SDLop - X11 cursors and pointer (mouse), split from sdlop_x11.c (SDL3 layout: src/video/sdlop_x11/SDL_x11cursors.c). Zlib license, see LICENSE. */

#include "sdlop_x11_internal.h"
#include "internal/scancode_evdev.h"
#include "internal/sdlop_xkb_dyn.h"
#include "../sdlop_xcursor.h"


/* ------------------------------------------------------------------ */
/* cursors and pointer                                                 */
/* ------------------------------------------------------------------ */

static void x11_find_argb_format(void)
{
    if (sdlop_x11.render_checked) {
        return;
    }
    sdlop_x11.render_checked = true;
    if (!SDLOP_X11_HaveModule(SDLOP_X11_MOD_RENDER) || SDLOP_HintFlag("SDLOP_X11_NO_RENDER", false)) {
        return;
    }
    const xcb_query_extension_reply_t *ext = X11_xcb_get_extension_data(sdlop_x11.conn, X11_xcb_render_id);
    if (!ext || !ext->present) {
        return;
    }
    xcb_render_query_pict_formats_reply_t *r = X11_xcb_render_query_pict_formats_reply(
        sdlop_x11.conn, X11_xcb_render_query_pict_formats(sdlop_x11.conn), NULL);
    if (!r) {
        return;
    }
    for (xcb_render_pictforminfo_iterator_t it = X11_xcb_render_query_pict_formats_formats_iterator(r); it.rem;
         X11_xcb_render_pictforminfo_next(&it)) {
        const xcb_render_pictforminfo_t *f = it.data;
        if (f->type == XCB_RENDER_PICT_TYPE_DIRECT && f->depth == 32 && f->direct.alpha_mask == 0xff &&
            f->direct.alpha_shift == 24 && f->direct.red_mask == 0xff && f->direct.red_shift == 16 &&
            f->direct.green_mask == 0xff && f->direct.green_shift == 8 && f->direct.blue_mask == 0xff &&
            f->direct.blue_shift == 0) {
            sdlop_x11.argb_format = f->id;
            break;
        }
    }
    free(r);
}

/* ARGB cursor through RENDER (premultiplied, as the server expects) */
static xcb_cursor_t create_argb_cursor(const Uint32 *argb, int w, int h, int pitch_px, int hot_x, int hot_y)
{
    x11_find_argb_format();
    if (!sdlop_x11.argb_format || (size_t)w * (size_t)h * 4 + 64 > sdlop_x11.max_request_bytes) {
        return XCB_CURSOR_NONE;
    }
    uint32_t *pm_data = (uint32_t *)malloc((size_t)w * (size_t)h * 4);
    if (!pm_data) {
        return XCB_CURSOR_NONE;
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const Uint32 p = argb[(size_t)y * (size_t)pitch_px + (size_t)x];
            const Uint32 a = p >> 24;
            const Uint32 r = ((p >> 16) & 0xff) * a / 255;
            const Uint32 g = ((p >> 8) & 0xff) * a / 255;
            const Uint32 b = (p & 0xff) * a / 255;
            pm_data[(size_t)y * (size_t)w + (size_t)x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    xcb_pixmap_t pm = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_pixmap(sdlop_x11.conn, 32, pm, sdlop_x11.root, (uint16_t)w, (uint16_t)h);
    xcb_gcontext_t gc = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_gc(sdlop_x11.conn, gc, pm, 0, NULL);
    X11_xcb_put_image(sdlop_x11.conn, XCB_IMAGE_FORMAT_Z_PIXMAP, pm, gc, (uint16_t)w, (uint16_t)h, 0, 0, 0, 32,
                      (uint32_t)w * (uint32_t)h * 4, (const uint8_t *)pm_data);
    X11_xcb_free_gc(sdlop_x11.conn, gc);
    free(pm_data);
    xcb_render_picture_t pic = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_render_create_picture(sdlop_x11.conn, pic, pm, sdlop_x11.argb_format, 0, NULL);
    xcb_cursor_t cursor = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_render_create_cursor(sdlop_x11.conn, cursor, pic, (uint16_t)hot_x, (uint16_t)hot_y);
    X11_xcb_render_free_picture(sdlop_x11.conn, pic);
    X11_xcb_free_pixmap(sdlop_x11.conn, pm);
    return cursor;
}

/* two-colour fallback (no RENDER): alpha >= 50% is opaque, light pixels
 * become white, the rest black (SDL3 X11_CreatePixmapCursor) */
static xcb_cursor_t create_bitmap_cursor(const Uint32 *argb, int w, int h, int pitch_px, int hot_x, int hot_y)
{
    const xcb_setup_t *setup = X11_xcb_get_setup(sdlop_x11.conn);
    const int pad = setup->bitmap_format_scanline_pad ? setup->bitmap_format_scanline_pad : 32;
    const bool msb = setup->bitmap_format_bit_order == XCB_IMAGE_ORDER_MSB_FIRST;
    const size_t stride = (size_t)(((w + pad - 1) / pad) * pad / 8);
    uint8_t *src = (uint8_t *)calloc(stride * (size_t)h, 1);
    uint8_t *mask = (uint8_t *)calloc(stride * (size_t)h, 1);
    if (!src || !mask) {
        free(src);
        free(mask);
        return XCB_CURSOR_NONE;
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const Uint32 p = argb[(size_t)y * (size_t)pitch_px + (size_t)x];
            const uint8_t bit = msb ? (uint8_t)(0x80u >> (x & 7)) : (uint8_t)(1u << (x & 7));
            const size_t i = (size_t)y * stride + (size_t)(x >> 3);
            if ((p >> 24) >= 0x80) {
                mask[i] |= bit;
                const unsigned lum = ((p >> 16) & 0xff) * 30 + ((p >> 8) & 0xff) * 59 + (p & 0xff) * 11;
                if (lum >= 128 * 100) {
                    src[i] |= bit;
                }
            }
        }
    }
    xcb_pixmap_t pms = X11_xcb_generate_id(sdlop_x11.conn);
    xcb_pixmap_t pmm = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_pixmap(sdlop_x11.conn, 1, pms, sdlop_x11.root, (uint16_t)w, (uint16_t)h);
    X11_xcb_create_pixmap(sdlop_x11.conn, 1, pmm, sdlop_x11.root, (uint16_t)w, (uint16_t)h);
    xcb_gcontext_t gc = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_gc(sdlop_x11.conn, gc, pms, 0, NULL);
    X11_xcb_put_image(sdlop_x11.conn, XCB_IMAGE_FORMAT_XY_BITMAP, pms, gc, (uint16_t)w, (uint16_t)h, 0, 0, 0, 1,
                      (uint32_t)(stride * (size_t)h), src);
    X11_xcb_put_image(sdlop_x11.conn, XCB_IMAGE_FORMAT_XY_BITMAP, pmm, gc, (uint16_t)w, (uint16_t)h, 0, 0, 0, 1,
                      (uint32_t)(stride * (size_t)h), mask);
    X11_xcb_free_gc(sdlop_x11.conn, gc);
    free(src);
    free(mask);
    xcb_cursor_t cursor = X11_xcb_generate_id(sdlop_x11.conn);
    /* foreground (source bit 1) white, background black */
    X11_xcb_create_cursor(sdlop_x11.conn, cursor, pms, pmm, 0xffff, 0xffff, 0xffff, 0, 0, 0, (uint16_t)hot_x, (uint16_t)hot_y);
    X11_xcb_free_pixmap(sdlop_x11.conn, pms);
    X11_xcb_free_pixmap(sdlop_x11.conn, pmm);
    return cursor;
}

static xcb_cursor_t create_image_cursor(const Uint32 *argb, int w, int h, int pitch_px, int hot_x, int hot_y)
{
    xcb_cursor_t c = create_argb_cursor(argb, w, h, pitch_px, hot_x, hot_y);
    if (!c) {
        c = create_bitmap_cursor(argb, w, h, pitch_px, hot_x, hot_y);
    }
    return c;
}

static struct sdlop_xcursor_theme *x11_cursor_theme(void)
{
    if (!sdlop_x11.cursor_theme_tried) {
        sdlop_x11.cursor_theme_tried = true;
        int size = (int)(24.0f * (sdlop_x11.content_scale > 0.0f ? sdlop_x11.content_scale : 1.0f) + 0.5f);
        const char *ss = getenv("XCURSOR_SIZE");
        if (ss) {
            long v = strtol(ss, NULL, 10);
            if (v >= 8 && v <= 256) {
                size = (int)v;
            }
        }
        sdlop_x11.cursor_theme = sdlop_xcursor_theme_load(getenv("XCURSOR_THEME"), size);
    }
    return sdlop_x11.cursor_theme;
}

/* glyph from the core "cursor" font (X11/cursorfont.h numbering) */
static unsigned x11_legacy_cursor_shape(SDL_SystemCursor id)
{
    switch (id) {
    case SDL_SYSTEM_CURSOR_TEXT: return 152;        /* XC_xterm */
    case SDL_SYSTEM_CURSOR_WAIT: return 150;        /* XC_watch */
    case SDL_SYSTEM_CURSOR_CROSSHAIR: return 130;   /* XC_tcross */
    case SDL_SYSTEM_CURSOR_PROGRESS: return 150;    /* XC_watch */
    case SDL_SYSTEM_CURSOR_NWSE_RESIZE: return 134; /* XC_top_left_corner */
    case SDL_SYSTEM_CURSOR_NESW_RESIZE: return 136; /* XC_top_right_corner */
    case SDL_SYSTEM_CURSOR_EW_RESIZE: return 108;   /* XC_sb_h_double_arrow */
    case SDL_SYSTEM_CURSOR_NS_RESIZE: return 116;   /* XC_sb_v_double_arrow */
    case SDL_SYSTEM_CURSOR_MOVE: return 52;         /* XC_fleur */
    case SDL_SYSTEM_CURSOR_NOT_ALLOWED: return 88;  /* XC_pirate */
    case SDL_SYSTEM_CURSOR_POINTER: return 60;      /* XC_hand2 */
    case SDL_SYSTEM_CURSOR_NW_RESIZE: return 134;   /* XC_top_left_corner */
    case SDL_SYSTEM_CURSOR_N_RESIZE: return 138;    /* XC_top_side */
    case SDL_SYSTEM_CURSOR_NE_RESIZE: return 136;   /* XC_top_right_corner */
    case SDL_SYSTEM_CURSOR_E_RESIZE: return 96;     /* XC_right_side */
    case SDL_SYSTEM_CURSOR_SE_RESIZE: return 14;    /* XC_bottom_right_corner */
    case SDL_SYSTEM_CURSOR_S_RESIZE: return 16;     /* XC_bottom_side */
    case SDL_SYSTEM_CURSOR_SW_RESIZE: return 12;    /* XC_bottom_left_corner */
    case SDL_SYSTEM_CURSOR_W_RESIZE: return 70;     /* XC_left_side */
    default: return 68;                             /* XC_left_ptr */
    }
}

static const char *x11_legacy_cursor_name(SDL_SystemCursor id)
{
    switch (id) {
    case SDL_SYSTEM_CURSOR_TEXT: return "xterm";
    case SDL_SYSTEM_CURSOR_WAIT: return "watch";
    case SDL_SYSTEM_CURSOR_CROSSHAIR: return "tcross";
    case SDL_SYSTEM_CURSOR_PROGRESS: return "left_ptr_watch";
    case SDL_SYSTEM_CURSOR_NWSE_RESIZE: return "top_left_corner";
    case SDL_SYSTEM_CURSOR_NESW_RESIZE: return "top_right_corner";
    case SDL_SYSTEM_CURSOR_EW_RESIZE: return "sb_h_double_arrow";
    case SDL_SYSTEM_CURSOR_NS_RESIZE: return "sb_v_double_arrow";
    case SDL_SYSTEM_CURSOR_MOVE: return "fleur";
    case SDL_SYSTEM_CURSOR_NOT_ALLOWED: return "crossed_circle";
    case SDL_SYSTEM_CURSOR_POINTER: return "hand2";
    case SDL_SYSTEM_CURSOR_NW_RESIZE: return "top_left_corner";
    case SDL_SYSTEM_CURSOR_N_RESIZE: return "top_side";
    case SDL_SYSTEM_CURSOR_NE_RESIZE: return "top_right_corner";
    case SDL_SYSTEM_CURSOR_E_RESIZE: return "right_side";
    case SDL_SYSTEM_CURSOR_SE_RESIZE: return "bottom_right_corner";
    case SDL_SYSTEM_CURSOR_S_RESIZE: return "bottom_side";
    case SDL_SYSTEM_CURSOR_SW_RESIZE: return "bottom_left_corner";
    case SDL_SYSTEM_CURSOR_W_RESIZE: return "left_side";
    default: return "left_ptr";
    }
}

static xcb_cursor_t create_system_cursor(SDL_SystemCursor id)
{
    /* themed first (SDL3: XcursorLibraryLoadCursor with the CSS name,
     * its fallback, then the legacy X name), core font glyph last */
    struct sdlop_xcursor_theme *theme = x11_cursor_theme();
    if (theme) {
        const char *fallback = NULL;
        const char *names[3];
        names[0] = SDLOP_GetCSSCursorName(id, &fallback);
        names[1] = fallback;
        names[2] = x11_legacy_cursor_name(id);
        for (int i = 0; i < 3; ++i) {
            struct sdlop_xcursor *xc = names[i] ? sdlop_xcursor_theme_get_cursor(theme, names[i]) : NULL;
            if (xc && xc->image_count > 0) {
                const struct sdlop_xcursor_image *img = xc->images[0];
                xcb_cursor_t c = create_argb_cursor((const Uint32 *)img->buffer, (int)img->width, (int)img->height,
                                                    (int)img->width, (int)SDL_min(img->hotspot_x, img->width - 1),
                                                    (int)SDL_min(img->hotspot_y, img->height - 1));
                if (c) {
                    return c;
                }
                break;
            }
        }
    }
    const unsigned shape = x11_legacy_cursor_shape(id);
    xcb_font_t font = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_open_font(sdlop_x11.conn, font, 6, "cursor");
    xcb_cursor_t c = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_glyph_cursor(sdlop_x11.conn, c, font, font, (uint16_t)shape, (uint16_t)(shape + 1), 0, 0, 0, 0xffff,
                                0xffff, 0xffff);
    X11_xcb_close_font(sdlop_x11.conn, font);
    return c;
}

 bool x11_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    xcb_cursor_t c;
    if (cursor->surface) {
        SDL_Surface *s = cursor->surface; /* ARGB8888 */
        c = create_image_cursor((const Uint32 *)s->pixels, s->w, s->h, s->pitch / 4, cursor->hot_x, cursor->hot_y);
    } else {
        c = create_system_cursor(cursor->system_id);
    }
    if (!c) {
        return SDL_SetError("Couldn't create X11 cursor");
    }
    cursor->internal = (void *)(uintptr_t)c;
    x11_flush();
    return true;
}

 void x11_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    xcb_cursor_t c = (xcb_cursor_t)(uintptr_t)cursor->internal;
    if (c && sdlop_x11.conn) {
        if (sdlop_x11.current_cursor == c) {
            sdlop_x11.current_cursor = XCB_CURSOR_NONE;
        }
        X11_xcb_free_cursor(sdlop_x11.conn, c);
        x11_flush();
    }
    cursor->internal = NULL;
}

/* the cursor a window shows: blank in relative mode, a resize cursor over
 * SDL_HITTEST_RESIZE_* areas (stock), else SDL's current cursor */
static uint32_t window_cursor(SDL_Window *window)
{
    static const SDL_SystemCursor ids[] = {
        SDL_SYSTEM_CURSOR_NW_RESIZE, SDL_SYSTEM_CURSOR_N_RESIZE, SDL_SYSTEM_CURSOR_NE_RESIZE,
        SDL_SYSTEM_CURSOR_E_RESIZE,  SDL_SYSTEM_CURSOR_SE_RESIZE, SDL_SYSTEM_CURSOR_S_RESIZE,
        SDL_SYSTEM_CURSOR_SW_RESIZE, SDL_SYSTEM_CURSOR_W_RESIZE
    };
    X11WindowData *wd = x11_wdata(window);
    if (sdlop_x11.relative_window == window) {
        return sdlop_x11.blank_cursor;
    }
    const int rc = wd ? wd->hit_test_result : SDL_HITTEST_NORMAL;
    if (window->hit_test && sdlop_x11.current_cursor != sdlop_x11.blank_cursor && rc >= SDL_HITTEST_RESIZE_TOPLEFT &&
        rc <= SDL_HITTEST_RESIZE_LEFT) {
        if (!sdlop_x11.hit_test_cursors[rc]) {
            sdlop_x11.hit_test_cursors[rc] = create_system_cursor(ids[rc - SDL_HITTEST_RESIZE_TOPLEFT]);
        }
        if (sdlop_x11.hit_test_cursors[rc]) {
            return sdlop_x11.hit_test_cursors[rc];
        }
    }
    return sdlop_x11.current_cursor;
}

 void x11_update_hit_test(SDL_Window *window, int x, int y, bool force)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !window->hit_test || (!force && SDL_GetMouseState(NULL, NULL) != 0)) {
        return;
    }
    const SDL_Point p = { x, y };
    const int rc = (int)window->hit_test(window, &p, window->hit_test_data);
    if (rc != wd->hit_test_result || force) {
        wd->hit_test_result = rc;
        uint32_t v = window_cursor(window);
        X11_xcb_change_window_attributes(sdlop_x11.conn, wd->xid, XCB_CW_CURSOR, &v);
    }
}

/* EWMH interactive move / resize by the WM, which needs the pointer
 * (implicit grab of the press included) released first (stock) */
 void x11_send_moveresize(SDL_Window *window, int16_t root_x, int16_t root_y, uint32_t direction)
{
    X11WindowData *wd = x11_wdata(window);
    X11_xcb_ungrab_pointer(sdlop_x11.conn, XCB_CURRENT_TIME);
    sdlop_x11.pointer_grabbed = false;
    sdlop_x11.confine_window = sdlop_x11.capture_window = NULL; /* re-confined on the next focus */
    x11_send_client_message(wd->xid, sdlop_x11.atom._NET_WM_MOVERESIZE, (uint32_t)root_x, (uint32_t)root_y, direction,
                        1 /* button */, 1 /* source: application */);
    x11_flush();
}

/* a left press on a draggable / resize area: the WM takes over */
 bool x11_trigger_hit_test(SDL_Window *window, int16_t root_x, int16_t root_y)
{
    X11WindowData *wd = x11_wdata(window);
    if (!wd || !window->hit_test) {
        return false;
    }
    if (wd->hit_test_result == SDL_HITTEST_DRAGGABLE) {
        /* some WMs get confused by a move racing the click-to-focus of the
         * same press: wait for the focus (stock) */
        if (window->flags & SDL_WINDOW_INPUT_FOCUS) {
            x11_send_moveresize(window, root_x, root_y, NET_WM_MOVERESIZE_MOVE);
        } else {
            wd->pending_move = true;
            wd->pending_move_x = root_x;
            wd->pending_move_y = root_y;
        }
        return true;
    }
    if (wd->hit_test_result >= SDL_HITTEST_RESIZE_TOPLEFT && wd->hit_test_result <= SDL_HITTEST_RESIZE_LEFT) {
        /* _NET_WM_MOVERESIZE_SIZE_TOPLEFT (0) .. _SIZE_LEFT (7): SDL's order */
        x11_send_moveresize(window, root_x, root_y, (uint32_t)(wd->hit_test_result - SDL_HITTEST_RESIZE_TOPLEFT));
        return true;
    }
    return false;
}

 bool x11_SetWindowHitTest(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (wd) {
        wd->hit_test_result = SDL_HITTEST_NORMAL;
        wd->pending_move = false;
        if (enabled && sdlop.mouse_focus == window && sdlop.mouse_has_position) {
            x11_update_hit_test(window, (int)sdlop.mouse_x, (int)sdlop.mouse_y, true);
        }
        uint32_t v = window_cursor(window);
        X11_xcb_change_window_attributes(sdlop_x11.conn, wd->xid, XCB_CW_CURSOR, &v);
        x11_flush();
    }
    return true;
}

/* the WM's window menu (GTK protocol, understood by mutter, KWin, xfwm4,
 * openbox ...; stock) at window coordinates x, y */
/* SDL_SetWindowShape: as stock, the alpha channel (stretched to the window
 * size) becomes the input shape - pixels with alpha 0 let clicks through;
 * what is visible is up to the ARGB contents. NULL restores the default. */
 bool x11_UpdateWindowShape(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *shape)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return SDL_SetError("Invalid window");
    }
    if (!sdlop_x11.has_shape) {
        return SDL_Unsupported();
    }
    if (!shape) {
        X11_xcb_shape_mask(sdlop_x11.conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, wd->xid, 0, 0, XCB_NONE);
        x11_flush();
        return true;
    }
    const int w = window->w, h = window->h;
    if (w <= 0 || h <= 0) {
        return true;
    }
    SDL_Surface *stretched = NULL;
    if (shape->w != w || shape->h != h) {
        stretched = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB32);
        if (!stretched) {
            return false;
        }
        if (!SDL_StretchSurface(shape, NULL, stretched, NULL, SDL_SCALEMODE_LINEAR)) {
            SDL_DestroySurface(stretched);
            return false;
        }
        shape = stretched;
    }
    /* 1-bit image in the server's bitmap format (scanline pad, bit order) */
    const xcb_setup_t *setup = X11_xcb_get_setup(sdlop_x11.conn);
    const int pad = setup->bitmap_format_scanline_pad ? setup->bitmap_format_scanline_pad : 32;
    const size_t stride = (size_t)(((w + pad - 1) / pad) * pad) / 8;
    const bool msb = setup->bitmap_format_bit_order == XCB_IMAGE_ORDER_MSB_FIRST;
    uint8_t *bits = (uint8_t *)calloc((size_t)h, stride);
    if (!bits) {
        if (stretched) {
            SDL_DestroySurface(stretched);
        }
        return SDL_OutOfMemory();
    }
    for (int y = 0; y < h; y++) {
        /* ARGB32 is A,R,G,B in memory: alpha is byte 0 */
        const Uint8 *a = (const Uint8 *)shape->pixels + (size_t)y * (size_t)shape->pitch;
        uint8_t *row = bits + (size_t)y * stride;
        for (int x = 0; x < w; x++, a += 4) {
            if (*a != SDL_ALPHA_TRANSPARENT) {
                row[x / 8] |= (uint8_t)(msb ? 0x80 >> (x % 8) : 1 << (x % 8));
            }
        }
    }
    if (stretched) {
        SDL_DestroySurface(stretched);
    }
    xcb_pixmap_t pm = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_pixmap(sdlop_x11.conn, 1, pm, wd->xid, (uint16_t)w, (uint16_t)h);
    xcb_gcontext_t gc = X11_xcb_generate_id(sdlop_x11.conn);
    X11_xcb_create_gc(sdlop_x11.conn, gc, pm, 0, NULL);
    int rows = (int)((sdlop_x11.max_request_bytes - 64) / stride);
    if (rows < 1) {
        rows = 1;
    }
    for (int y = 0; y < h; y += rows) {
        const int n = SDL_min(rows, h - y);
        X11_xcb_put_image(sdlop_x11.conn, XCB_IMAGE_FORMAT_XY_PIXMAP, pm, gc, (uint16_t)w, (uint16_t)n, 0, (int16_t)y, 0, 1,
                          (uint32_t)(stride * (size_t)n), bits + (size_t)y * stride);
    }
    free(bits);
    X11_xcb_shape_mask(sdlop_x11.conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, wd->xid, 0, 0, pm);
    X11_xcb_free_gc(sdlop_x11.conn, gc);
    X11_xcb_free_pixmap(sdlop_x11.conn, pm);
    x11_flush();
    return true;
}

/* SDL_GetWindowICCProfile: the screen's profile from the root window */
 void *x11_GetWindowICCProfile(SDLop_VideoDevice *device, SDL_Window *window, size_t *size)
{
    (void)device;
    (void)window;
    xcb_get_property_reply_t *r =
        sdlop_x11.icc_atom ? X11_xcb_get_property_reply(sdlop_x11.conn,
                                                  X11_xcb_get_property(sdlop_x11.conn, 0, sdlop_x11.root, sdlop_x11.icc_atom,
                                                                       XCB_GET_PROPERTY_TYPE_ANY, 0, 1u << 24),
                                                  NULL)
                     : NULL;
    const int len = (r && r->format == 8 && r->type != XCB_NONE) ? X11_xcb_get_property_value_length(r) : 0;
    if (len <= 0) {
        free(r);
        SDL_SetError("Screen is not calibrated.");
        return NULL;
    }
    void *data = SDL_malloc((size_t)len);
    if (data) {
        memcpy(data, X11_xcb_get_property_value(r), (size_t)len);
        *size = (size_t)len;
    }
    free(r);
    return data;
}

 void x11_ShowWindowSystemMenu(SDLop_VideoDevice *device, SDL_Window *window, int x, int y)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return;
    }
    int rx = x, ry = y;
    xcb_translate_coordinates_reply_t *tr = X11_xcb_translate_coordinates_reply(
        sdlop_x11.conn, X11_xcb_translate_coordinates(sdlop_x11.conn, wd->xid, sdlop_x11.root, (int16_t)x, (int16_t)y), NULL);
    if (tr) {
        rx = tr->dst_x;
        ry = tr->dst_y;
        free(tr);
    }
    x11_send_client_message(wd->xid, sdlop_x11.atom._GTK_SHOW_WINDOW_MENU, 0 /* device */, (uint32_t)rx, (uint32_t)ry, 0, 0);
    x11_flush();
}

 bool x11_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor)
{
    (void)device;
    xcb_cursor_t c = cursor ? (xcb_cursor_t)(uintptr_t)cursor->internal : sdlop_x11.blank_cursor;
    sdlop_x11.current_cursor = c;
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        X11WindowData *wd = x11_wdata(w);
        if (!wd) {
            continue;
        }
        uint32_t v = window_cursor(w);
        X11_xcb_change_window_attributes(sdlop_x11.conn, wd->xid, XCB_CW_CURSOR, &v);
    }
    x11_flush();
    return true;
}

 bool x11_WarpMouse(SDLop_VideoDevice *device, SDL_Window *window, float x, float y)
{
    (void)device;
    X11WindowData *wd = x11_wdata(window);
    if (!wd) {
        return false;
    }
    X11_xcb_warp_pointer(sdlop_x11.conn, XCB_WINDOW_NONE, wd->xid, 0, 0, 0, 0, (int16_t)SDL_lroundf(x),
                         (int16_t)SDL_lroundf(y));
    x11_flush();
    return true;
}

 bool x11_WarpMouseGlobal(SDLop_VideoDevice *device, float x, float y)
{
    (void)device;
    X11_xcb_warp_pointer(sdlop_x11.conn, XCB_WINDOW_NONE, sdlop_x11.root, 0, 0, 0, 0, (int16_t)SDL_lroundf(x),
                         (int16_t)SDL_lroundf(y));
    x11_flush();
    return true;
}

 bool x11_CaptureMouse(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    if (window) {
        X11WindowData *wd = x11_wdata(window);
        if (!wd || sdlop_x11.pointer_grabbed || sdlop_x11.confine_window) {
            return true; /* an existing grab already delivers everything */
        }
        if (sdlop_x11.capture_window == window) {
            return true;
        }
        xcb_grab_pointer_reply_t *r = X11_xcb_grab_pointer_reply(
            sdlop_x11.conn,
            X11_xcb_grab_pointer(sdlop_x11.conn, 1, wd->xid,
                                 XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                                     XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_ENTER_WINDOW |
                                     XCB_EVENT_MASK_LEAVE_WINDOW,
                                 XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_WINDOW_NONE, XCB_CURSOR_NONE,
                                 XCB_CURRENT_TIME),
            NULL);
        bool ok = r && r->status == XCB_GRAB_STATUS_SUCCESS;
        free(r);
        if (!ok) {
            return SDL_SetError("Failed to capture the mouse");
        }
        sdlop_x11.capture_window = window;
    } else if (sdlop_x11.capture_window) {
        X11_xcb_ungrab_pointer(sdlop_x11.conn, XCB_CURRENT_TIME);
        sdlop_x11.capture_window = NULL;
    }
    x11_flush();
    return true;
}

 SDL_MouseButtonFlags x11_GetGlobalMouseState(SDLop_VideoDevice *device, float *x, float *y)
{
    (void)device;
    SDL_MouseButtonFlags buttons = 0;
    xcb_query_pointer_reply_t *r =
        X11_xcb_query_pointer_reply(sdlop_x11.conn, X11_xcb_query_pointer(sdlop_x11.conn, sdlop_x11.root), NULL);
    if (r) {
        *x = (float)r->root_x;
        *y = (float)r->root_y;
        if (r->mask & XCB_BUTTON_MASK_1) {
            buttons |= SDL_BUTTON_LMASK;
        }
        if (r->mask & XCB_BUTTON_MASK_2) {
            buttons |= SDL_BUTTON_MMASK;
        }
        if (r->mask & XCB_BUTTON_MASK_3) {
            buttons |= SDL_BUTTON_RMASK;
        }
        free(r);
    }
    /* X1/X2 are not in the core mask; use what SDL has seen */
    buttons |= sdlop.mouse_buttons & (SDL_BUTTON_X1MASK | SDL_BUTTON_X2MASK);
    return buttons;
}
