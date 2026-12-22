/* SDLop - X11 displays (modes), split from sdlop_x11.c (SDL3 layout: src/video/sdlop_x11/SDL_x11displays.c). Zlib license, see LICENSE. */

#include "sdlop_x11_internal.h"
#include "internal/scancode_evdev.h"
#include "internal/sdlop_xkb_dyn.h"
#include "../sdlop_xcursor.h"


/* ------------------------------------------------------------------ */
/* displays (RandR >= 1.5 monitors, else the root window)              */
/* ------------------------------------------------------------------ */

static float x11_global_content_scale(void)
{
    /* SDL3 order: explicit override, Xft.dpi, XSETTINGS, GDK_SCALE */
    const char *env = SDL_GetHint(SDL_HINT_VIDEO_X11_SCALING_FACTOR);
    if (env && *env) {
        float f = strtof(env, NULL);
        if (f >= 1.0f && f <= 10.0f) {
            return f;
        }
    }
    char *res = NULL;
    float scale = 0.0f;
    if (x11_get_property_bytes(sdlop_x11.root, sdlop_x11.atom.RESOURCE_MANAGER, XCB_ATOM_STRING, &res) > 0) {
        for (char *line = res; line && *line;) {
            char *nl = strchr(line, '\n');
            if (nl) {
                *nl = '\0';
            }
            if (strncmp(line, "Xft.dpi:", 8) == 0) {
                float dpi = strtof(line + 8, NULL);
                if (dpi > 0.0f) {
                    scale = dpi / 96.0f;
                }
            }
            line = nl ? nl + 1 : NULL;
        }
    }
    free(res);
    /* then XSETTINGS: the GDK window scale, Xft/DPI in 1024ths */
    int value;
    if (scale <= 0.0f && SDLOP_X11_XSettings_GetInt("Gdk/WindowScalingFactor", &value) && value > 0) {
        scale = (float)value;
    }
    if (scale <= 0.0f && SDLOP_X11_XSettings_GetInt("Xft/DPI", &value) && value > 0) {
        scale = (float)value / 1024.0f / 96.0f;
    }
    if (scale <= 0.0f) {
        env = getenv("GDK_SCALE");
        if (env && *env) {
            scale = (float)atoi(env);
        }
    }
    return scale >= 1.0f ? scale : 1.0f;
}

static int mode_refresh_mhz(const xcb_randr_mode_info_t *m)
{
    uint64_t vtotal = m->vtotal;
    if (m->mode_flags & XCB_RANDR_MODE_FLAG_DOUBLE_SCAN) {
        vtotal *= 2;
    }
    if (m->mode_flags & XCB_RANDR_MODE_FLAG_INTERLACE) {
        vtotal /= 2;
    }
    if (!m->htotal || !vtotal) {
        return 0;
    }
    return (int)(((uint64_t)m->dot_clock * 1000u) / ((uint64_t)m->htotal * vtotal));
}

static const xcb_randr_mode_info_t *find_mode(xcb_randr_get_screen_resources_current_reply_t *res,
                                               xcb_randr_mode_t id)
{
    xcb_randr_mode_info_t *modes = X11_xcb_randr_get_screen_resources_current_modes(res);
    int n = X11_xcb_randr_get_screen_resources_current_modes_length(res);
    for (int i = 0; i < n; i++) {
        if (modes[i].id == id) {
            return &modes[i];
        }
    }
    return NULL;
}

/* modes + current refresh of the first output driving a monitor */
static void fill_output_modes(X11Monitor *mon, xcb_randr_get_screen_resources_current_reply_t *res,
                              xcb_randr_output_t output)
{
    xcb_randr_get_output_info_reply_t *oi = X11_xcb_randr_get_output_info_reply(
        sdlop_x11.conn, X11_xcb_randr_get_output_info(sdlop_x11.conn, output, res->config_timestamp), NULL);
    if (!oi) {
        return;
    }
    if (oi->crtc != XCB_NONE) {
        xcb_randr_get_crtc_info_reply_t *ci = X11_xcb_randr_get_crtc_info_reply(
            sdlop_x11.conn, X11_xcb_randr_get_crtc_info(sdlop_x11.conn, oi->crtc, res->config_timestamp), NULL);
        if (ci) {
            const xcb_randr_mode_info_t *cur = find_mode(res, ci->mode);
            if (cur) {
                mon->refresh_mhz = mode_refresh_mhz(cur);
            }
            free(ci);
        }
    }
    xcb_randr_mode_t *ids = X11_xcb_randr_get_output_info_modes(oi);
    int n = X11_xcb_randr_get_output_info_modes_length(oi);
    for (int i = 0; i < n && mon->num_modes < (int)SDL_arraysize(mon->modes); i++) {
        const xcb_randr_mode_info_t *m = find_mode(res, ids[i]);
        if (!m || (m->mode_flags & XCB_RANDR_MODE_FLAG_INTERLACE)) {
            continue;
        }
        mon->mode_ids[mon->num_modes] = m->id;
        SDL_DisplayMode *dm = &mon->modes[mon->num_modes++];
        memset(dm, 0, sizeof(*dm));
        dm->format = SDL_PIXELFORMAT_ARGB8888;
        dm->w = m->width;
        dm->h = m->height;
        dm->pixel_density = 1.0f;
        int mhz = mode_refresh_mhz(m);
        if (mhz > 0) {
            dm->refresh_rate = mhz / 1000.0f;
            dm->refresh_rate_numerator = mhz;
            dm->refresh_rate_denominator = 1000;
        }
    }
    free(oi);
}

static int enumerate_monitors(X11Monitor *out, int max)
{
    int count = 0;
    if (sdlop_x11.randr_monitors) {
        xcb_randr_get_monitors_reply_t *mr = X11_xcb_randr_get_monitors_reply(
            sdlop_x11.conn, X11_xcb_randr_get_monitors(sdlop_x11.conn, sdlop_x11.root, 1), NULL);
        xcb_randr_get_screen_resources_current_reply_t *res = X11_xcb_randr_get_screen_resources_current_reply(
            sdlop_x11.conn, X11_xcb_randr_get_screen_resources_current(sdlop_x11.conn, sdlop_x11.root), NULL);
        if (mr) {
            xcb_randr_monitor_info_iterator_t it = X11_xcb_randr_get_monitors_monitors_iterator(mr);
            for (; it.rem && count < max; X11_xcb_randr_monitor_info_next(&it)) {
                xcb_randr_monitor_info_t *mi = it.data;
                if (mi->width == 0 || mi->height == 0) {
                    continue;
                }
                X11Monitor *mon = &out[count];
                memset(mon, 0, sizeof(*mon));
                mon->rect.x = mi->x;
                mon->rect.y = mi->y;
                mon->rect.w = mi->width;
                mon->rect.h = mi->height;
                mon->primary = mi->primary != 0;
                xcb_get_atom_name_reply_t *an = X11_xcb_get_atom_name_reply(
                    sdlop_x11.conn, X11_xcb_get_atom_name(sdlop_x11.conn, mi->name), NULL);
                if (an) {
                    int len = X11_xcb_get_atom_name_name_length(an);
                    if (len > (int)sizeof(mon->name) - 1) {
                        len = (int)sizeof(mon->name) - 1;
                    }
                    memcpy(mon->name, X11_xcb_get_atom_name_name(an), (size_t)len);
                    mon->name[len] = '\0';
                    free(an);
                }
                if (!mon->name[0]) {
                    snprintf(mon->name, sizeof(mon->name), "x11-%d", count + 1);
                }
                if (res && X11_xcb_randr_monitor_info_outputs_length(mi) > 0) {
                    mon->output = X11_xcb_randr_monitor_info_outputs(mi)[0];
                    fill_output_modes(mon, res, mon->output);
                }
                count++;
            }
            free(mr);
        }
        free(res);
    }
    if (count == 0 && max > 0) {
        X11Monitor *mon = &out[0];
        memset(mon, 0, sizeof(*mon));
        snprintf(mon->name, sizeof(mon->name), "x11-screen-%d", sdlop_x11.screen_num);
        mon->rect.w = sdlop_x11.screen->width_in_pixels;
        mon->rect.h = sdlop_x11.screen->height_in_pixels;
        mon->primary = true;
        count = 1;
    }
    /* SDL's primary display is the first one */
    for (int i = 1; i < count; i++) {
        if (out[i].primary) {
            X11Monitor tmp = out[0];
            out[0] = out[i];
            out[i] = tmp;
            break;
        }
    }
    return count;
}

static void apply_monitor_to_display(const X11Monitor *mon)
{
    int idx = SDLOP_GetDisplayIndexById(mon->display_id);
    if (idx < 0) {
        return;
    }
    sdlop.displays[idx].bounds = mon->rect;
    sdlop.displays[idx].content_scale = sdlop_x11.content_scale;
}

static X11ModeSave *x11_mode_save(SDL_DisplayID id)
{
    for (int i = 0; i < sdlop_x11.num_mode_saves; i++) {
        if (sdlop_x11.mode_saves[i].display_id == id) {
            return &sdlop_x11.mode_saves[i];
        }
    }
    return NULL;
}

 void x11_update_displays(bool send_events)
{
    X11Monitor fresh[SDLOP_MAX_DISPLAYS];
    int n = enumerate_monitors(fresh, SDLOP_MAX_DISPLAYS);
    float scale = x11_global_content_scale();
    bool scale_changed = scale != sdlop_x11.content_scale;
    sdlop_x11.content_scale = scale;

    /* keep displays whose name survived, drop the rest */
    for (int i = 0; i < sdlop_x11.num_monitors; i++) {
        X11Monitor *old = &sdlop_x11.monitors[i];
        int match = -1;
        for (int j = 0; j < n; j++) {
            if (strcmp(fresh[j].name, old->name) == 0 && fresh[j].display_id == 0) {
                match = j;
                break;
            }
        }
        if (match < 0) {
            SDLOP_DelDisplay(old->display_id, send_events);
            continue;
        }
        X11Monitor *nm = &fresh[match];
        nm->display_id = old->display_id;
        int idx = SDLOP_GetDisplayIndexById(nm->display_id);
        if (idx < 0) {
            continue;
        }
        SDLop_Display *d = &sdlop.displays[idx];
        if (nm->rect.x != old->rect.x || nm->rect.y != old->rect.y) {
            if (send_events) {
                SDLOP_SendDisplayEvent(nm->display_id, SDL_EVENT_DISPLAY_MOVED, 0, 0);
            }
        }
        /* while switched (exclusive fullscreen) the monitor shows the
         * fullscreen mode, not the desktop one */
        const int desk_mhz = d->desktop_mode.refresh_rate_denominator
                                 ? (int)((Sint64)d->desktop_mode.refresh_rate_numerator * 1000 /
                                         d->desktop_mode.refresh_rate_denominator)
                                 : 0;
        if (!x11_mode_save(nm->display_id) &&
            (nm->rect.w != d->desktop_mode.w || nm->rect.h != d->desktop_mode.h || nm->refresh_mhz != desk_mhz)) {
            d->desktop_mode.w = nm->rect.w;
            d->desktop_mode.h = nm->rect.h;
            d->desktop_mode.refresh_rate = nm->refresh_mhz / 1000.0f;
            d->desktop_mode.refresh_rate_numerator = nm->refresh_mhz;
            d->desktop_mode.refresh_rate_denominator = nm->refresh_mhz ? 1000 : 0;
            SDLOP_AddFullscreenDisplayMode(nm->display_id, &d->desktop_mode);
            if (send_events) {
                SDLOP_SendDisplayEvent(nm->display_id, SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED, 0, 0);
                SDLOP_SendDisplayEvent(nm->display_id, SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED, 0, 0);
            }
        }
        for (int m = 0; m < nm->num_modes; m++) {
            SDLOP_AddFullscreenDisplayMode(nm->display_id, &nm->modes[m]);
        }
        if (scale_changed && send_events) {
            SDLOP_SendDisplayEvent(nm->display_id, SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED, 0, 0);
        }
    }
    for (int j = 0; j < n; j++) {
        X11Monitor *nm = &fresh[j];
        if (nm->display_id) {
            continue;
        }
        nm->display_id = SDLOP_AddDisplay(nm->name, nm->rect.w, nm->rect.h, nm->refresh_mhz,
                                          nm->rect.w >= nm->rect.h ? SDL_ORIENTATION_LANDSCAPE
                                                                   : SDL_ORIENTATION_PORTRAIT,
                                          NULL, send_events);
        for (int m = 0; nm->display_id && m < nm->num_modes; m++) {
            SDLOP_AddFullscreenDisplayMode(nm->display_id, &nm->modes[m]);
        }
    }
    /* SDLOP_AddDisplay lays displays out left to right; X knows better */
    for (int j = 0; j < n; j++) {
        apply_monitor_to_display(&fresh[j]);
    }
    memcpy(sdlop_x11.monitors, fresh, sizeof(X11Monitor) * (size_t)n);
    sdlop_x11.num_monitors = n;

    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        if (w->display_scale != scale) {
            w->display_scale = scale;
            SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED, 0, 0);
        }
        SDLOP_UpdateWindowDisplay(w);
    }
}

/* stock X11_SetDisplayMode, minus its single-monitor screen size: the
 * screen becomes the bounding box of every lit crtc with this one resized */
 bool x11_SetDisplayMode(SDLop_VideoDevice *device, SDLop_Display *display, const SDL_DisplayMode *mode)
{
    (void)device;
    const SDL_DisplayID id = display->id;
    X11Monitor *mon = NULL;
    for (int i = 0; i < sdlop_x11.num_monitors; i++) {
        if (sdlop_x11.monitors[i].display_id == id) {
            mon = &sdlop_x11.monitors[i];
        }
    }
    if (!sdlop_x11.has_randr || !mon || !mon->output) {
        return SDL_SetError("XRandR mode switching unavailable on this display");
    }
    X11ModeSave *save = x11_mode_save(id);
    const bool to_desktop = mode->w == display->desktop_mode.w && mode->h == display->desktop_mode.h &&
                            fabsf(mode->refresh_rate - display->desktop_mode.refresh_rate) < 0.01f;
    xcb_randr_mode_t want = XCB_NONE;
    if (to_desktop) {
        if (!save) {
            return true; /* never left it */
        }
        want = save->desktop_mode;
    } else {
        for (int i = 0; i < mon->num_modes && want == XCB_NONE; i++) {
            const SDL_DisplayMode *m = &mon->modes[i];
            if (m->w == mode->w && m->h == mode->h && fabsf(m->refresh_rate - mode->refresh_rate) < 0.01f) {
                want = mon->mode_ids[i];
            }
        }
        if (want == XCB_NONE) {
            return SDL_SetError("Display mode %dx%d@%g not offered by XRandR", mode->w, mode->h,
                                (double)mode->refresh_rate);
        }
    }

    xcb_randr_get_screen_resources_current_reply_t *res = X11_xcb_randr_get_screen_resources_current_reply(
        sdlop_x11.conn, X11_xcb_randr_get_screen_resources_current(sdlop_x11.conn, sdlop_x11.root), NULL);
    if (!res) {
        return SDL_SetError("Couldn't get XRandR screen resources");
    }
    bool ok = false;
    xcb_randr_get_output_info_reply_t *oi = X11_xcb_randr_get_output_info_reply(
        sdlop_x11.conn, X11_xcb_randr_get_output_info(sdlop_x11.conn, mon->output, res->config_timestamp), NULL);
    xcb_randr_get_crtc_info_reply_t *ci = NULL;
    if (oi && oi->crtc != XCB_NONE) {
        ci = X11_xcb_randr_get_crtc_info_reply(
            sdlop_x11.conn, X11_xcb_randr_get_crtc_info(sdlop_x11.conn, oi->crtc, res->config_timestamp), NULL);
    }
    const xcb_randr_mode_info_t *mi = find_mode(res, want);
    if (!ci || !mi) {
        SDL_SetError("Couldn't get XRandR output/crtc info");
        goto done;
    }
    if (ci->mode == want) {
        ok = true;
        goto done;
    }
    const xcb_randr_crtc_t crtc = oi->crtc;
    const bool sideways = (ci->rotation & (XCB_RANDR_ROTATION_ROTATE_90 | XCB_RANDR_ROTATION_ROTATE_270)) != 0;
    int screen_w = ci->x + (sideways ? mi->height : mi->width);
    int screen_h = ci->y + (sideways ? mi->width : mi->height);
    xcb_randr_crtc_t *crtcs = X11_xcb_randr_get_screen_resources_current_crtcs(res);
    for (int i = 0; i < X11_xcb_randr_get_screen_resources_current_crtcs_length(res); i++) {
        if (crtcs[i] == crtc) {
            continue;
        }
        xcb_randr_get_crtc_info_reply_t *o = X11_xcb_randr_get_crtc_info_reply(
            sdlop_x11.conn, X11_xcb_randr_get_crtc_info(sdlop_x11.conn, crtcs[i], res->config_timestamp), NULL);
        if (o) {
            if (o->mode != XCB_NONE) {
                screen_w = SDL_max(screen_w, o->x + o->width);
                screen_h = SDL_max(screen_h, o->y + o->height);
            }
            free(o);
        }
    }
    /* keep the physical size ratio the server started with */
    const int mm_w = sdlop_x11.screen->width_in_pixels
                         ? (int)((Sint64)screen_w * sdlop_x11.screen->width_in_millimeters / sdlop_x11.screen->width_in_pixels)
                         : 0;
    const int mm_h = sdlop_x11.screen->height_in_pixels
                         ? (int)((Sint64)screen_h * sdlop_x11.screen->height_in_millimeters / sdlop_x11.screen->height_in_pixels)
                         : 0;
    const xcb_randr_mode_t was = ci->mode;

    X11_xcb_grab_server(sdlop_x11.conn);
    xcb_randr_set_crtc_config_reply_t *r = X11_xcb_randr_set_crtc_config_reply(
        sdlop_x11.conn,
        X11_xcb_randr_set_crtc_config(sdlop_x11.conn, crtc, XCB_CURRENT_TIME, res->config_timestamp, 0, 0, XCB_NONE,
                                      ci->rotation, 0, NULL),
        NULL);
    const bool disabled = r && r->status == XCB_RANDR_SET_CONFIG_SUCCESS;
    xcb_timestamp_t cfg = res->config_timestamp;
    free(r);
    if (disabled) {
        /* BadMatch/BadValue here are known and harmless (stock SDL #4561, #4840) */
        free(X11_xcb_request_check(sdlop_x11.conn, X11_xcb_randr_set_screen_size_checked(
                                                 sdlop_x11.conn, sdlop_x11.root, (uint16_t)screen_w, (uint16_t)screen_h,
                                                 (uint32_t)SDL_max(mm_w, 1), (uint32_t)SDL_max(mm_h, 1))));
        xcb_randr_output_t out = mon->output;
        r = X11_xcb_randr_set_crtc_config_reply(
            sdlop_x11.conn,
            X11_xcb_randr_set_crtc_config(sdlop_x11.conn, crtc, XCB_CURRENT_TIME, cfg, ci->x, ci->y, want, ci->rotation,
                                          1, &out),
            NULL);
        ok = r && r->status == XCB_RANDR_SET_CONFIG_SUCCESS;
        if (!ok) {
            /* light the crtc up again the way it was */
            free(r);
            r = X11_xcb_randr_set_crtc_config_reply(
                sdlop_x11.conn,
                X11_xcb_randr_set_crtc_config(sdlop_x11.conn, crtc, XCB_CURRENT_TIME, cfg, ci->x, ci->y, was,
                                              ci->rotation, 1, &out),
                NULL);
        }
        free(r);
    }
    X11_xcb_ungrab_server(sdlop_x11.conn);
    x11_flush();
    if (!ok) {
        SDL_SetError("XRandR refused the mode switch");
        goto done;
    }
    if (to_desktop) {
        *save = sdlop_x11.mode_saves[--sdlop_x11.num_mode_saves];
    } else if (!save && sdlop_x11.num_mode_saves < (int)SDL_arraysize(sdlop_x11.mode_saves)) {
        sdlop_x11.mode_saves[sdlop_x11.num_mode_saves].display_id = id;
        sdlop_x11.mode_saves[sdlop_x11.num_mode_saves].desktop_mode = was;
        sdlop_x11.num_mode_saves++;
    }

done:
    free(ci);
    free(oi);
    free(res);
    if (ok) {
        /* bounds follow now (fullscreen windows are fitted to them), not
         * when the RandR notify comes round */
        x11_update_displays(true);
        sdlop_x11.displays_dirty = false;
    }
    return ok;
}

 void x11_init_randr(void)
{
    if (!SDLOP_X11_HAVE(RANDR)) {
        return;
    }
    const xcb_query_extension_reply_t *ext = X11_xcb_get_extension_data(sdlop_x11.conn, X11_xcb_randr_id);
    if (!ext || !ext->present) {
        return;
    }
    xcb_randr_query_version_reply_t *v =
        X11_xcb_randr_query_version_reply(sdlop_x11.conn, X11_xcb_randr_query_version(sdlop_x11.conn, 1, 5), NULL);
    if (!v) {
        return;
    }
    sdlop_x11.has_randr = true;
    sdlop_x11.randr_event_base = ext->first_event;
    sdlop_x11.randr_monitors = v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 5);
    free(v);
    X11_xcb_randr_select_input(sdlop_x11.conn, sdlop_x11.root,
                               XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE |
                                   XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE);
}
