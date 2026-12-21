/*
  SDLop - KMSDRM display init, hotplug, mode selection, split from sdlop_kmsdrm.c (SDL3 layout).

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

 bool kmsdrm_init_displays(void)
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
 void kmsdrm_restore_original_mode(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd)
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

 void kmsdrm_deinit_displays(void)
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
 drmModeModeInfo kmsdrm_select_mode_for_window(SDL_Window *window, KMSDRM_DisplayData *dd, bool fullscreen)
{
    if (fullscreen && window->has_fullscreen_mode && window->fullscreen_mode.w > 0) {
        return kmsdrm_select_exclusive_mode(dd, &window->fullscreen_mode);
    }
    return kmsdrm_select_mode(dd, window->w, window->h, fullscreen);
}
