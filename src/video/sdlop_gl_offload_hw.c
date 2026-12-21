/* SDLop - GL offload: proc lookup, EGL config picking, hardware-GPU
   detection. Split from sdlop_gl_offload.c at its section banners. */
#include "sdlop_gl_offload_internal.h"
#if SDLOP_HAVE_EGL
SDLOP_GLOffloadState offload = { .render_fd = -1 };
#endif

#if SDLOP_HAVE_EGL

SDL_FunctionPointer lookup_gl_proc(const char *proc)
{
    if (!proc) {
        return NULL;
    }
    if (SDLOP_EGL_eglGetProcAddress) {
        SDL_FunctionPointer fn = SDLOP_EGL_eglGetProcAddress(proc);
        if (fn) {
            return fn;
        }
    }
    void *sym = dlsym(RTLD_DEFAULT, proc);
    if (sym) {
        return (SDL_FunctionPointer)(uintptr_t)sym;
    }
    if (!offload.gl_fallback_tried) {
        offload.gl_fallback_tried = true;
        static const char *const candidates[] = {
            "libGLESv2.so.2",
            "libGLESv2.so",
            "libGL.so.1",
            "libGL.so",
        };
        for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
            offload.gl_fallback_lib = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
            if (offload.gl_fallback_lib) {
                break;
            }
        }
    }
    if (offload.gl_fallback_lib) {
        sym = dlsym(offload.gl_fallback_lib, proc);
        if (sym) {
            return (SDL_FunctionPointer)(uintptr_t)sym;
        }
    }
    return NULL;
}

SDL_FunctionPointer SDLOP_GLOffload_GetProcAddress(const char *proc)
{
    return lookup_gl_proc(proc);
}

const char *SDLOP_GLOffload_QueryCurrentRenderer(void)
{
    SDLOP_PFN_glGetString p_glGetString =
        (SDLOP_PFN_glGetString)lookup_gl_proc("glGetString");
    if (!p_glGetString) {
        return NULL;
    }
    return (const char *)p_glGetString(GL_RENDERER_);
}

/* ------------------------------------------------------------------ */
/* EGL config picking                                                  */
/* ------------------------------------------------------------------ */

static bool pick_offload_config(EGLDisplay dpy,
                                uint32_t api,
                                bool is_pbuffer,
                                uint32_t visual_id,
                                int r, int g, int b, int a,
                                int depth, int stencil, int samples,
                                EGLConfig *out)
{
    EGLint renderable;
    if (api == EGL_OPENGL_API) {
        renderable = EGL_OPENGL_BIT;
    } else {
        renderable = SDLOP_EGL_ESRenderableType(dpy);
    }

    EGLint attribs[28];
    int n = 0;
    attribs[n++] = EGL_SURFACE_TYPE;    attribs[n++] = is_pbuffer ? EGL_PBUFFER_BIT : EGL_WINDOW_BIT;
    attribs[n++] = EGL_RENDERABLE_TYPE; attribs[n++] = renderable;
    attribs[n++] = EGL_COLOR_BUFFER_TYPE; attribs[n++] = EGL_RGB_BUFFER;
    attribs[n++] = EGL_RED_SIZE;        attribs[n++] = r;
    attribs[n++] = EGL_GREEN_SIZE;      attribs[n++] = g;
    attribs[n++] = EGL_BLUE_SIZE;       attribs[n++] = b;
    attribs[n++] = EGL_ALPHA_SIZE;      attribs[n++] = a;
    attribs[n++] = EGL_DEPTH_SIZE;      attribs[n++] = depth;
    attribs[n++] = EGL_STENCIL_SIZE;    attribs[n++] = stencil;
    if (samples > 0) {
        attribs[n++] = EGL_SAMPLE_BUFFERS; attribs[n++] = 1;
        attribs[n++] = EGL_SAMPLES;        attribs[n++] = samples;
    }
    attribs[n++] = EGL_NONE;

    EGLConfig configs[128];
    EGLint num = 0;
    if (!SDLOP_EGL_eglChooseConfig(dpy, attribs, configs, 128, &num) || num == 0) {
        return false;
    }

    int best = -1;
    int32_t best_diff = INT32_MAX;
    for (int i = 0; i < num; i++) {
        if (!is_pbuffer && visual_id != 0) {
            EGLint vis = 0;
            if (!SDLOP_EGL_eglGetConfigAttrib(dpy, configs[i], EGL_NATIVE_VISUAL_ID, &vis) ||
                (uint32_t)vis != visual_id) {
                continue;
            }
        }
        static const EGLint sattrs[] = {
            EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_ALPHA_SIZE,
            EGL_DEPTH_SIZE, EGL_STENCIL_SIZE
        };
        const int svals[] = { r, g, b, a, depth, stencil };
        int32_t diff = 0;
        bool ok = true;
        for (size_t j = 0; j < sizeof(sattrs) / sizeof(sattrs[0]); j++) {
            EGLint val = 0;
            if (!SDLOP_EGL_eglGetConfigAttrib(dpy, configs[i], sattrs[j], &val)) {
                ok = false;
                break;
            }
            diff += (val >= svals[j]) ? (val - svals[j]) : (svals[j] - val);
        }
        if (!ok) {
            continue;
        }
        if (best == -1 || diff < best_diff) {
            best = i;
            best_diff = diff;
        }
    }
    if (best < 0) {
        return false;
    }
    *out = configs[best];
    return true;
}

EGLConfig config_for_offload_context(SDLOP_GLOffloadContext *ctx)
{
    EGLConfig cfg = NULL;
    EGLint id = 0;
    if (SDLOP_EGL_eglQueryContext(offload.dpy, ctx->egl_ctx, EGL_CONFIG_ID, &id)) {
        EGLint attribs[3] = { EGL_CONFIG_ID, id, EGL_NONE };
        EGLConfig cfgs[1];
        EGLint num = 0;
        if (SDLOP_EGL_eglChooseConfig(offload.dpy, attribs, cfgs, 1, &num) && num == 1) {
            return cfgs[0];
        }
    }
    uint32_t vis = offload.is_pbuffer ? 0 : offload.gbm_visual_id;
    if (pick_offload_config(offload.dpy, ctx->api, offload.is_pbuffer, vis,
                            sdlop_glattrs.red_size, sdlop_glattrs.green_size,
                            sdlop_glattrs.blue_size, sdlop_glattrs.alpha_size,
                            sdlop_glattrs.depth_size, sdlop_glattrs.stencil_size,
                            sdlop_glattrs.multisamplesamples, &cfg)) {
        return cfg;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Hardware GPU detection                                              */
/* ------------------------------------------------------------------ */


void save_egl_state(SavedEGLState *s)
{
    s->dpy = SDLOP_EGL_eglGetCurrentDisplay ? SDLOP_EGL_eglGetCurrentDisplay() : EGL_NO_DISPLAY;
    s->ctx = SDLOP_EGL_eglGetCurrentContext ? SDLOP_EGL_eglGetCurrentContext() : EGL_NO_CONTEXT;
    s->draw = SDLOP_EGL_eglGetCurrentSurface ? SDLOP_EGL_eglGetCurrentSurface(EGL_DRAW) : EGL_NO_SURFACE;
    s->read = SDLOP_EGL_eglGetCurrentSurface ? SDLOP_EGL_eglGetCurrentSurface(EGL_READ) : EGL_NO_SURFACE;
    s->api = SDLOP_EGL_eglQueryAPI ? SDLOP_EGL_eglQueryAPI() : EGL_OPENGL_ES_API;
}

void restore_egl_state(const SavedEGLState *s)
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
    save_egl_state(&saved);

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

    restore_egl_state(&saved);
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
                snprintf(offload.desc, sizeof(offload.desc), "%s (%s)", renderer, node);
            } else {
                snprintf(offload.desc, sizeof(offload.desc), "%s", renderer);
            }
            offload.dpy = dpy;
            offload.is_pbuffer = true;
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
    save_egl_state(&saved);

    bool is_hw = false;
    struct gbm_surface *gs = SDLOP_GBM_gbm_surface_create(gbm, 16, 16, visual_id, GBM_BO_USE_RENDERING);
    if (!gs) {
        restore_egl_state(&saved);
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
        if (!pick_offload_config(dpy, apis[i].api, false, visual_id, 8, 8, 8, 0, 0, 0, 0, &cfg)) {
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
    restore_egl_state(&saved);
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
    offload.gbm_ref_held = true;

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
            snprintf(offload.desc, sizeof(offload.desc), "%s (%s)", renderer, path);
            offload.dpy = dpy;
            offload.gbm_dev = gbm;
            offload.render_fd = fd;
            offload.gbm_visual_id = vis;
            offload.is_pbuffer = false;
            return true;
        }
        SDLOP_EGL_eglTerminate(dpy);
        SDLOP_GBM_gbm_device_destroy(gbm);
        close(fd);
    }

    SDLOP_GBM_UnloadSymbols();
    offload.gbm_ref_held = false;
    return false;
}
#endif

void SDLOP_GLOffload_SetPreferGBM(bool prefer)
{
    offload.prefer_gbm = prefer;
}

bool SDLOP_GLOffload_HasGBM(void)
{
#ifdef SDLop_VIDEO_KMSDRM
    return offload.available && !offload.is_pbuffer && offload.gbm_dev != NULL;
#else
    return false;
#endif
}

bool SDLOP_GLOffload_HasHardwareGPU(void)
{
    if (offload.probed) {
        return offload.available;
    }
    offload.probed = true;
    offload.available = false;

    if (!SDLOP_EGL_LoadSymbols()) {
        return false;
    }
    offload.egl_ref_held = true;

#ifdef SDLop_VIDEO_KMSDRM
    if (offload.prefer_gbm) {
        if (probe_gbm_render_nodes()) {
            offload.available = true;
            return true;
        }
        if (probe_egl_devices()) {
            offload.available = true;
            return true;
        }
        SDLOP_EGL_UnloadSymbols();
        offload.egl_ref_held = false;
        return false;
    }
#endif

    if (probe_egl_devices()) {
        offload.available = true;
        return true;
    }
#ifdef SDLop_VIDEO_KMSDRM
    if (probe_gbm_render_nodes()) {
        offload.available = true;
        return true;
    }
#endif

    SDLOP_EGL_UnloadSymbols();
    offload.egl_ref_held = false;
    return false;
}

const char *SDLOP_GLOffload_GetGPUDescription(void)
{
    return offload.available ? offload.desc : NULL;
}

/* ------------------------------------------------------------------ */
/* Context and surface lifecycle                                       */
/* ------------------------------------------------------------------ */

#endif /* SDLOP_HAVE_EGL */
