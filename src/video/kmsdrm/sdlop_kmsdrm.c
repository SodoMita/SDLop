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

KMSDRM_DeviceData kmsdrm;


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

 void kmsdrm_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SDL_LogMessage(SDL_LOG_CATEGORY_VIDEO, SDL_LOG_PRIORITY_INFO, "%s", buf);
}

 int flip_timeout_ms(void)
{
    int t = env_int("SDLOP_KMSDRM_FLIP_TIMEOUT_MS", 1500);
    return t < 50 ? 50 : t;
}

 bool is_permission_error(int err)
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

 bool kmsdrm_connector_check_vrr_capable(int fd, uint32_t connector_id, const char *name)
{
    uint64_t value = 0;
    if (!kmsdrm_prop_get_value(fd, connector_id, DRM_MODE_OBJECT_CONNECTOR, name, &value)) {
        return false;
    }
    return value != 0;
}

 bool KMSDRM_CrtcGetVrr(int fd, uint32_t crtc_id)
{
    uint64_t value = 0;
    if (!kmsdrm_prop_get_value(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED", &value)) {
        return false;
    }
    return value != 0;
}

 void KMSDRM_CrtcSetVrr(int fd, uint32_t crtc_id, bool enabled)
{
    kmsdrm_prop_set_value(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED", enabled ? 1 : 0);
}

/* panel orientation is a *connector* property ("panel orientation"), enum
 * valued; map it to degrees (0 = unknown/normal). SDLop has no display
 * properties API, so the value is stored on the display and logged. */
 int KMSDRM_ConnectorGetOrientation(int fd, uint32_t connector_id)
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
/* Window lifecycle                                                    */
/* ------------------------------------------------------------------ */

 bool kmsdrm_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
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

 bool kmsdrm_Init(SDLop_VideoDevice *device)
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
