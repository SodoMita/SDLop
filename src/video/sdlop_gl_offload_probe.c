/* SDLop - headless GPU offload: hardware GPU detection (EGL device /
   GBM render-node probing), split from sdlop_gl_offload.c.
   Zlib license, see LICENSE. */

#ifdef SDLop_VIDEO_KMSDRM
#include "kmsdrm/sdlop_kmsdrm_dyn.h"
#include <gbm.h>
#endif

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include "sdlop_gl_offload_internal.h"

#if SDLOP_HAVE_EGL

/* ------------------------------------------------------------------ */
/* Hardware GPU detection                                              */
/* ------------------------------------------------------------------ */

void SDLOP_save_egl_state(SavedEGLState *s)
{
    s->dpy = SDLOP_EGL_eglGetCurrentDisplay ? SDLOP_EGL_eglGetCurrentDisplay() : EGL_NO_DISPLAY;
    s->ctx = SDLOP_EGL_eglGetCurrentContext ? SDLOP_EGL_eglGetCurrentContext() : EGL_NO_CONTEXT;
    s->draw = SDLOP_EGL_eglGetCurrentSurface ? SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) : EGL_NO_SURFACE;
    s->read = SDLOP_EGL_eglGetCurrentSurface ? SDLOP_EGL_eglGetCurrentSurface(EGL_READ) : EGL_NO_SURFACE;
    s->api = SDLOP_EGL_eglQueryAPI ? SDLOP_EGL_eglQueryAPI() : EGL_OPENGL_ES_API;
}

void SDLOP_restore_egl_state(const SavedEGLState *s)
{
    if (SDLOP_EGL_eglBindAPI && s->api) {
        SDLOP_EGL_eglBindAPI(s->api);
    }
    if (SDLOP_EGL_eglMakeCurrent) {
        if (s->dpy != EGL_NO_DISPLAY && s->ctx != EGL_NO_CONTEXT) {
            SDLOP_EGL_eglMakeCurrent(s->dpy, s->draw, s->read, s->ctx);
        } else if (s->dpy != EGL_NO_DISPLAY) {
            SDLOP_EGL_eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
    }
}

static EGLDisplay get_platform_display(EGLenum platform, void *native_display)
{
    SDLOP_PFN_eglGetPlatformDisplayEXT p_get =
        (SDLOP_PFN_eglGetPlatformDisplayEXT)SDLOP_EGL_eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!p_get) {
        p_get = (SDLOP_PFN_eglGetPlatformDisplayEXT)SDLOP_EGL_eglGetProcAddress("eglGetPlatformDisplay");
    }
    if (!p_get) {
        return EGL_NO_DISPLAY;
    }
    return p_get(platform, native_display, NULL);
}

/* Probe an initialized EGLDisplay (pbuffer mode) to check whether its GL
 * renderer is hardware-accelerated. Saves and restores caller EGL state. */
static bool probe_pbuffer_display_is_hw(EGLDisplay dpy, char *renderer_out, size_t renderer_cap)
{
    SavedEGLState saved;
    SDLOP_save_egl_state(&saved);

    bool is_hw = false;
    static const struct { uint32_t api; EGLint bit; } apis[] = {
        { EGL_OPENGL_ES_API, EGL_OPENGL_ES2_BIT },
        { EGL_OPENGL_API,    EGL_OPENGL_BIT },
    };

    for (size_t i = 0; i < sizeof(apis) / sizeof(apis[0]) && !is_hw; i++) {
        if (!SDLOP_EGL_eglBindAPI(apis[i].api)) {
            continue;
        }
        EGLint cfg_attribs[] = {
            EGL_SURFACE_TYPE,      EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE,   apis[i].bit,
            EGL_COLOR_BUFFER_TYPE, EGL_RGB_BUFFER,
            EGL_RED_SIZE,   8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE,  8,
            EGL_NONE
        };
        EGLConfig cfg = NULL;
        EGLint num = 0;
        if (!SDLOP_EGL_eglChooseConfig(dpy, cfg_attribs, &cfg, 1, &num) || num == 0) {
            continue;
        }
        EGLint pb_attribs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        EGLSurface surf = SDLOP_EGL_eglCreatePbufferSurface(dpy, cfg, pb_attribs);
        if (surf == EGL_NO_SURFACE) {
            continue;
        }
        EGLint ctx_attribs[4];
        if (apis[i].api == EGL_OPENGL_ES_API) {
            ctx_attribs[0] = EGL_CONTEXT_CLIENT_VERSION;
            ctx_attribs[1] = 2;
            ctx_attribs[2] = EGL_NONE;
        } else {
            ctx_attribs[0] = EGL_NONE;
        }
        EGLContext ctx = SDLOP_EGL_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attribs);
        if (ctx != EGL_NO_CONTEXT) {
            if (SDLOP_EGL_eglMakeCurrent(dpy, surf, surf, ctx)) {
                const char *r = SDLOP_GLOffload_QueryCurrentRenderer();
                if (r && *r && !SDLOP_GLOffload_IsSoftwareRenderer(r)) {
                    is_hw = true;
                    if (renderer_out && renderer_cap > 0) {
                        snprintf(renderer_out, renderer_cap, "%s", r);
                    }
                }
                SDLOP_EGL_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
            SDLOP_EGL_eglDestroyContext(dpy, ctx);
        }
        SDLOP_EGL_eglDestroySurface(dpy, surf);
    }

    SDLOP_restore_egl_state(&saved);
    return is_hw;
}

static bool probe_egl_devices(void)
{
    SDLOP_PFN_eglQueryDevicesEXT p_query_devices =
        (SDLOP_PFN_eglQueryDevicesEXT)SDLOP_EGL_eglGetProcAddress("eglQueryDevicesEXT");
    SDLOP_PFN_eglQueryDeviceStringEXT p_query_dev_str =
        (SDLOP_PFN_eglQueryDeviceStringEXT)SDLOP_EGL_eglGetProcAddress("eglQueryDeviceStringEXT");
    if (!p_query_devices) {
        return false;
    }

    EGLint num_devs = 0;
    if (!p_query_devices(0, NULL, &num_devs) || num_devs <= 0) {
        return false;
    }
    if (num_devs > 32) {
        num_devs = 32;
    }
    SDLOP_EGLDeviceEXT devs[32];
    EGLint got = 0;
    if (!p_query_devices(num_devs, devs, &got) || got <= 0) {
        return false;
    }

    for (EGLint i = 0; i < got; i++) {
        const char *dev_exts = p_query_dev_str ? p_query_dev_str(devs[i], EGL_EXTENSIONS) : NULL;
        if (dev_exts && strstr(dev_exts, "EGL_MESA_device_software") != NULL) {
            continue; /* explicitly a software EGL device */
        }

        EGLDisplay dpy = get_platform_display(EGL_PLATFORM_DEVICE_EXT, devs[i]);
        if (dpy == EGL_NO_DISPLAY) {
            continue;
        }
        EGLint maj = 0, min = 0;
        if (!SDLOP_EGL_eglInitialize(dpy, &maj, &min)) {
            continue;
        }
        char renderer[112] = { 0 };
        if (probe_pbuffer_display_is_hw(dpy, renderer, sizeof(renderer))) {
            const char *node = NULL;
            if (p_query_dev_str && dev_exts && strstr(dev_exts, "EGL_EXT_device_drm")) {
                node = p_query_dev_str(devs[i], EGL_DRM_RENDER_NODE_FILE_EXT);
                if (!node) {
                    node = p_query_dev_str(devs[i], EGL_DRM_DEVICE_FILE_EXT);
                }
            }
            if (node && *node) {
                snprintf(sdlop_gl_offload.desc, sizeof(sdlop_gl_offload.desc), "%s (%s)", renderer, node);
            } else {
                snprintf(sdlop_gl_offload.desc, sizeof(sdlop_gl_offload.desc), "%s", renderer);
            }
            sdlop_gl_offload.dpy = dpy;
            sdlop_gl_offload.is_pbuffer = true;
            return true;
        }
        SDLOP_EGL_eglTerminate(dpy);
    }
    return false;
}

#ifdef SDLop_VIDEO_KMSDRM
static bool probe_gbm_display_is_hw(EGLDisplay dpy,
                                    struct gbm_device *gbm,
                                    uint32_t visual_id,
                                    char *renderer_out,
                                    size_t renderer_cap)
{
    SavedEGLState saved;
    SDLOP_save_egl_state(&saved);

    bool is_hw = false;
    struct gbm_surface *gs = SDLOP_GBM_gbm_surface_create(gbm, 16, 16, visual_id, GBM_BO_USE_RENDERING);
    if (!gs) {
        SDLOP_restore_egl_state(&saved);
        return false;
    }

    static const struct { uint32_t api; EGLint bit; } apis[] = {
        { EGL_OPENGL_ES_API, EGL_OPENGL_ES2_BIT },
        { EGL_OPENGL_API,    EGL_OPENGL_BIT },
    };

    for (size_t i = 0; i < sizeof(apis) / sizeof(apis[0]) && !is_hw; i++) {
        if (!SDLOP_EGL_eglBindAPI(apis[i].api)) {
            continue;
        }
        EGLConfig cfg = NULL;
        if (!SDLOP_pick_offload_config(dpy, apis[i].api, false, visual_id, 8, 8, 8, 0, 0, 0, 0, &cfg)) {
            continue;
        }
        EGLSurface surf = SDLOP_EGL_eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
        if (surf == EGL_NO_SURFACE) {
            continue;
        }
        EGLint ctx_attribs[4];
        if (apis[i].api == EGL_OPENGL_ES_API) {
            ctx_attribs[0] = EGL_CONTEXT_CLIENT_VERSION;
            ctx_attribs[1] = 2;
            ctx_attribs[2] = EGL_NONE;
        } else {
            ctx_attribs[0] = EGL_NONE;
        }
        EGLContext ctx = SDLOP_EGL_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attribs);
        if (ctx != EGL_NO_CONTEXT) {
            if (SDLOP_EGL_eglMakeCurrent(dpy, surf, surf, ctx)) {
                const char *r = SDLOP_GLOffload_QueryCurrentRenderer();
                if (r && *r && !SDLOP_GLOffload_IsSoftwareRenderer(r)) {
                    is_hw = true;
                    if (renderer_out && renderer_cap > 0) {
                        snprintf(renderer_out, renderer_cap, "%s", r);
                    }
                }
                SDLOP_EGL_eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
            SDLOP_EGL_eglDestroyContext(dpy, ctx);
        }
        SDLOP_EGL_eglDestroySurface(dpy, surf);
    }

    SDLOP_GBM_gbm_surface_destroy(gs);
    SDLOP_restore_egl_state(&saved);
    return is_hw;
}

static bool probe_gbm_render_nodes(void)
{
    DIR *dir = opendir("/dev/dri");
    if (!dir) {
        return false;
    }

    int indices[64];
    int count = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && count < 64) {
        if (strncmp(de->d_name, "renderD", 7) != 0 || de->d_name[7] == '\0') {
            continue;
        }
        bool all_digits = true;
        for (const char *p = de->d_name + 7; *p; p++) {
            if (*p < '0' || *p > '9') {
                all_digits = false;
                break;
            }
        }
        if (!all_digits) {
            continue;
        }
        int idx = atoi(de->d_name + 7);
        int i = count;
        while (i > 0 && indices[i - 1] > idx) {
            indices[i] = indices[i - 1];
            i--;
        }
        indices[i] = idx;
        count++;
    }
    closedir(dir);

    if (count == 0) {
        return false;
    }
    if (!SDLOP_GBM_LoadSymbols()) {
        return false;
    }
    sdlop_gl_offload.gbm_ref_held = true;

    for (int i = 0; i < count; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", indices[i]);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        struct gbm_device *gbm = SDLOP_GBM_gbm_create_device(fd);
        if (!gbm) {
            close(fd);
            continue;
        }
        uint32_t vis = 0;
        if (SDLOP_GBM_gbm_device_is_format_supported(gbm, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING)) {
            vis = GBM_FORMAT_XRGB8888;
        } else if (SDLOP_GBM_gbm_device_is_format_supported(gbm, GBM_FORMAT_ARGB8888, GBM_BO_USE_RENDERING)) {
            vis = GBM_FORMAT_ARGB8888;
        }
        if (!vis) {
            SDLOP_GBM_gbm_device_destroy(gbm);
            close(fd);
            continue;
        }

        EGLDisplay dpy = get_platform_display(EGL_PLATFORM_GBM_MESA, gbm);
        if (dpy == EGL_NO_DISPLAY) {
            dpy = SDLOP_EGL_eglGetDisplay((EGLNativeDisplayType)(uintptr_t)gbm);
        }
        if (dpy == EGL_NO_DISPLAY) {
            SDLOP_GBM_gbm_device_destroy(gbm);
            close(fd);
            continue;
        }
        EGLint maj = 0, min = 0;
        if (!SDLOP_EGL_eglInitialize(dpy, &maj, &min)) {
            SDLOP_GBM_gbm_device_destroy(gbm);
            close(fd);
            continue;
        }

        char renderer[112] = { 0 };
        if (probe_gbm_display_is_hw(dpy, gbm, vis, renderer, sizeof(renderer))) {
            snprintf(sdlop_gl_offload.desc, sizeof(sdlop_gl_offload.desc), "%s (%s)", renderer, path);
            sdlop_gl_offload.dpy = dpy;
            sdlop_gl_offload.gbm_dev = gbm;
            sdlop_gl_offload.render_fd = fd;
            sdlop_gl_offload.gbm_visual_id = vis;
            sdlop_gl_offload.is_pbuffer = false;
            return true;
        }
        SDLOP_EGL_eglTerminate(dpy);
        SDLOP_GBM_gbm_device_destroy(gbm);
        close(fd);
    }

    SDLOP_GBM_UnloadSymbols();
    sdlop_gl_offload.gbm_ref_held = false;
    return false;
}
#endif

void SDLOP_GLOffload_SetPreferGBM(bool prefer)
{
    sdlop_gl_offload.prefer_gbm = prefer;
}

bool SDLOP_GLOffload_HasGBM(void)
{
#ifdef SDLop_VIDEO_KMSDRM
    return sdlop_gl_offload.available && !sdlop_gl_offload.is_pbuffer && sdlop_gl_offload.gbm_dev != NULL;
#else
    return false;
#endif
}

bool SDLOP_GLOffload_HasHardwareGPU(void)
{
    if (sdlop_gl_offload.probed) {
        return sdlop_gl_offload.available;
    }
    sdlop_gl_offload.probed = true;
    sdlop_gl_offload.available = false;

    if (!SDLOP_EGL_LoadSymbols()) {
        return false;
    }
    sdlop_gl_offload.egl_ref_held = true;

#ifdef SDLop_VIDEO_KMSDRM
    if (sdlop_gl_offload.prefer_gbm) {
        if (probe_gbm_render_nodes()) {
            sdlop_gl_offload.available = true;
            return true;
        }
        if (probe_egl_devices()) {
            sdlop_gl_offload.available = true;
            return true;
        }
        SDLOP_EGL_UnloadSymbols();
        sdlop_gl_offload.egl_ref_held = false;
        return false;
    }
#endif

    if (probe_egl_devices()) {
        sdlop_gl_offload.available = true;
        return true;
    }
#ifdef SDLop_VIDEO_KMSDRM
    if (probe_gbm_render_nodes()) {
        sdlop_gl_offload.available = true;
        return true;
    }
#endif

    SDLOP_EGL_UnloadSymbols();
    sdlop_gl_offload.egl_ref_held = false;
    return false;
}

const char *SDLOP_GLOffload_GetGPUDescription(void)
{
    return sdlop_gl_offload.available ? sdlop_gl_offload.desc : NULL;
}


#else /* !SDLOP_HAVE_EGL */

void SDLOP_GLOffload_SetPreferGBM(bool prefer)
{
    (void)prefer;
}

bool SDLOP_GLOffload_HasGBM(void)
{
    return false;
}

bool SDLOP_GLOffload_HasHardwareGPU(void)
{
    return false;
}

const char *SDLOP_GLOffload_GetGPUDescription(void)
{
    return NULL;
}


#endif /* SDLOP_HAVE_EGL */
