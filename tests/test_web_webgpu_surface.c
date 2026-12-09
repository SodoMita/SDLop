#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop_webgpu.h>

/* Canvas surface configuration against a real device.
 *
 * The bridge resolves two things the caller may get wrong, and both are the
 * kind that present as a black or colour-swapped canvas rather than an error:
 *
 *   - a format that is not the browser's preferred canvas format
 *   - a composite alpha mode that has no GPUCanvasConfiguration equivalent
 *
 * Each case configures a surface and then asks the surface what it actually
 * has, so the assertions are about the configured state, not about what the
 * bridge claims in a log line. The alpha-mode case also covers the mode that
 * genuinely differs (premultiplied), because a bridge that coerced EVERYTHING
 * to opaque would pass a test that only checked the invalid ones.
 */

static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;
static SDL_Window *window;
static bool finished;
static void finish_test(bool success, const char *message)
{
    if (finished) return;
    finished = true;
    SDL_Log("%s WebGPU surface test: %s", success ? "PASS" : "FAIL", message);
}

/* The sRGB twin of a canvas colour format, or Undefined if it has none. */
static WGPUTextureFormat srgbTwin(WGPUTextureFormat format)
{
    switch (format) {
    case WGPUTextureFormat_BGRA8Unorm:    return WGPUTextureFormat_BGRA8UnormSrgb;
    case WGPUTextureFormat_BGRA8UnormSrgb: return WGPUTextureFormat_BGRA8Unorm;
    case WGPUTextureFormat_RGBA8Unorm:    return WGPUTextureFormat_RGBA8UnormSrgb;
    case WGPUTextureFormat_RGBA8UnormSrgb: return WGPUTextureFormat_RGBA8Unorm;
    default: return WGPUTextureFormat_Undefined;
    }
}

static void SDLCALL on_device(WGPURequestDeviceStatus status, WGPUDevice received,
                              WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPURequestDeviceStatus_Success || !received) {
        SDL_Log("device request: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "requestDevice failed");
        return;
    }
    device = received;

    WGPUSurface surface = SDLop_WebGPUCreateSurface(window, instance);
    if (!surface) {
        finish_test(false, "could not create a surface from the SDL window");
        return;
    }

    const WGPUTextureFormat preferredFormat =
        (WGPUTextureFormat)SDLop_WebGPUGetPreferredCanvasFormat();
    /* The "wrong format" case needs a format that is genuinely not the preferred
     * one, or it tests nothing. Pick whichever of the two usual canvas formats
     * the browser did not choose. */
    const WGPUTextureFormat otherFormat =
        preferredFormat == WGPUTextureFormat_BGRA8Unorm
            ? WGPUTextureFormat_RGBA8Unorm
            : WGPUTextureFormat_BGRA8Unorm;
    SDL_Log("preferred canvas format: %d (the wrong-format case uses %d)",
            (int)preferredFormat, (int)otherFormat);

    /* Reading the configuration back is what makes this a test: the bridge is
     * allowed to coerce, but the resulting state has to be one the browser
     * accepts, and the surface has to still be usable afterwards. */
    /* expectAlpha is what the surface must END UP with. Asserting the exact
     * value, rather than just "one of the two legal modes", is what makes a
     * rejected configure visible: a rejection leaves the previous - also legal
     * - configuration in place, so a loose check cannot tell them apart. */
    const struct {
        const char *name;
        WGPUTextureFormat format;
        int alphaMode;
        int expectAlpha;
        /* the base format's sRGB twin, as a view format, chosen to be tied to
         * whatever base format the caller asked for */
        bool withSrgbView;
    } cases[] = {
        { "preferred format, opaque",          preferredFormat,           (int)WGPUCompositeAlphaMode_Opaque,         (int)WGPUCompositeAlphaMode_Opaque,         false },
        { "preferred format, premultiplied",   preferredFormat,           (int)WGPUCompositeAlphaMode_Premultiplied,  (int)WGPUCompositeAlphaMode_Premultiplied,  false },
        { "preferred format, auto",            preferredFormat,           (int)WGPUCompositeAlphaMode_Auto,           (int)WGPUCompositeAlphaMode_Opaque,         false },
        { "preferred format, unpremultiplied", preferredFormat,           (int)WGPUCompositeAlphaMode_Unpremultiplied, (int)WGPUCompositeAlphaMode_Opaque,        false },
        { "wrong format, opaque",              otherFormat,               (int)WGPUCompositeAlphaMode_Opaque,         (int)WGPUCompositeAlphaMode_Opaque,         false },
        /* The interesting one: a viewFormats array tied to the format that
         * gets coerced away. An sRGB view over a linear canvas is how a page
         * gets gamma-correct drawing, so this is not a contrived pairing - and
         * if the view format is left dangling on the old base format,
         * configure() rejects the whole thing and the surface quietly keeps
         * its previous configuration. */
        { "wrong format with an sRGB view",    otherFormat,               (int)WGPUCompositeAlphaMode_Opaque,         (int)WGPUCompositeAlphaMode_Opaque,         true  },
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        config.device = device;
        config.format = cases[i].format;
        config.usage = WGPUTextureUsage_RenderAttachment;
        config.width = (uint32_t)w;
        config.height = (uint32_t)h;
        config.alphaMode = (WGPUCompositeAlphaMode)cases[i].alphaMode;

        WGPUTextureFormat viewFormat = WGPUTextureFormat_Undefined;
        if (cases[i].withSrgbView) {
            viewFormat = srgbTwin(cases[i].format);
            config.viewFormatCount = 1;
            config.viewFormats = &viewFormat;
        }

        /* Start from a known, different state. If the configure below throws in
         * the browser, the surface keeps this configuration - and reading it
         * back would silently "pass" a case that never took effect. Making the
         * previous state maximally different from the requested one turns that
         * into a detectable failure. */
        {
            WGPUSurfaceConfiguration seed = config;
            int sw = 0, sh = 0;
            SDL_GetWindowSizeInPixels(window, &sw, &sh);
            seed.format = preferredFormat;
            /* the mode the request is least likely to equal */
            seed.alphaMode = cases[i].alphaMode == (int)WGPUCompositeAlphaMode_Premultiplied
                ? WGPUCompositeAlphaMode_Opaque
                : WGPUCompositeAlphaMode_Premultiplied;
            wgpuSurfaceConfigure(surface, &seed);
            WGPUSurfaceConfiguration seeded = WGPU_SURFACE_CONFIGURATION_INIT;
            (void)seeded;
        }

        wgpuSurfaceConfigure(surface, &config);

        /* What did the surface END UP configured with? This is the whole
         * question: the bridge is allowed to coerce the caller's request, but
         * the resulting configuration must be one the browser accepts, which
         * means the format is the preferred one and the alpha mode is one of
         * the two the canvas compositor actually has. A bridge that forwarded
         * the caller's values verbatim fails here - and a surface that is
         * merely "still usable" does not catch it, because configure() throwing
         * leaves the previous configuration in place. */
        SDLop_WGPUSurfaceConfigurationInfo got;
        SDL_memset(&got, 0, sizeof got);
        const bool haveConfig =
            SDLop_WebGPUSurfaceGetConfiguration(surface, &got) == WGPUStatus_Success;

        if (!haveConfig) {
            char why[160];
            SDL_snprintf(why, sizeof why, "case '%s' left no readable configuration", cases[i].name);
            finish_test(false, why);
            wgpuSurfaceRelease(surface);
            return;
        }

        SDL_Log("  case '%s': asked format=%d alpha=%d -> configured format=%d alpha=%d",
                cases[i].name, (int)cases[i].format, cases[i].alphaMode,
                (int)got.format, (int)got.alphaMode);

        if (got.format != preferredFormat) {
            char why[200];
            SDL_snprintf(why, sizeof why,
                         "case '%s' left the surface on format %d, not the preferred %d",
                         cases[i].name, (int)got.format, (int)preferredFormat);
            SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(got);
            finish_test(false, why);
            wgpuSurfaceRelease(surface);
            return;
        }
        if (cases[i].withSrgbView) {
            /* The view format must have followed the base format: a live sRGB
             * view of the configured format, not the one that was asked for. */
            const WGPUTextureFormat wantView = srgbTwin(preferredFormat);
            const bool hasView = got.viewFormatCount > 0 && got.viewFormats &&
                                 got.viewFormats[0] == wantView;
            SDL_Log("  case '%s': viewFormatCount=%zu first=%d (want %d)",
                    cases[i].name, got.viewFormatCount,
                    got.viewFormatCount > 0 && got.viewFormats ? (int)got.viewFormats[0] : -1,
                    (int)wantView);
            if (!hasView) {
                char why[220];
                SDL_snprintf(why, sizeof why,
                             "case '%s' left viewFormats as [%d] after the base format was "
                             "coerced to %d - expected the sRGB twin %d",
                             cases[i].name,
                             got.viewFormatCount > 0 && got.viewFormats ? (int)got.viewFormats[0] : -1,
                             (int)preferredFormat, (int)wantView);
                SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(got);
                finish_test(false, why);
                wgpuSurfaceRelease(surface);
                return;
            }
        }
        if ((int)got.alphaMode != cases[i].expectAlpha) {
            char why[220];
            SDL_snprintf(why, sizeof why,
                         "case '%s' asked alpha=%d and the surface ended on alpha=%d, "
                         "expected %d - the configure was rejected or coerced wrongly",
                         cases[i].name, cases[i].alphaMode, (int)got.alphaMode,
                         cases[i].expectAlpha);
            SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(got);
            finish_test(false, why);
            wgpuSurfaceRelease(surface);
            return;
        }
        /* premultiplied must survive as premultiplied: a bridge that coerced
         * everything to opaque would pass the check above. */
        if (cases[i].alphaMode == (int)WGPUCompositeAlphaMode_Premultiplied &&
            got.alphaMode != WGPUCompositeAlphaMode_Premultiplied) {
            char why[200];
            SDL_snprintf(why, sizeof why,
                         "case '%s' asked for premultiplied and got alpha mode %d - the "
                         "coercion is too eager", cases[i].name, (int)got.alphaMode);
            SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(got);
            finish_test(false, why);
            wgpuSurfaceRelease(surface);
            return;
        }
        SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(got);

        WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
        wgpuSurfaceGetCurrentTexture(surface, &st);
        if (st.texture) {
            wgpuTextureRelease(st.texture);
        }
    }

    wgpuSurfaceRelease(surface);
    finish_test(true, "every surface configuration resolved to the preferred format and a "
                      "canvas-supported alpha mode, and premultiplied was preserved");
}

static void SDLCALL on_adapter(WGPURequestAdapterStatus status, WGPUAdapter result,
                               WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)userdata1; (void)userdata2;
    if (status != WGPURequestAdapterStatus_Success || !result) {
        SDL_Log("adapter request: %.*s", (int)message.length, message.data ? message.data : "");
        finish_test(false, "requestAdapter failed");
        return;
    }
    adapter = result;
    WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
    WGPURequestDeviceCallbackInfo info = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_device;
    wgpuAdapterRequestDevice(adapter, &desc, info);
}

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv)
{
    (void)appstate; (void)argc; (void)argv;
    if (!SDLop_WebGPUAvailable()) {
        SDL_Log("FAIL WebGPU surface test: this browser does not expose navigator.gpu");
        return SDL_APP_FAILURE;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Log("FAIL WebGPU surface test: SDL_Init: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    window = SDL_CreateWindow("webgpu surface", 64, 64, 0);
    if (!window) {
        SDL_Log("FAIL WebGPU surface test: SDL_CreateWindow: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    instance = wgpuCreateInstance(NULL);
    if (!instance) {
        finish_test(false, "createInstance failed");
        return SDL_APP_FAILURE;
    }
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    WGPURequestAdapterCallbackInfo info = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_adapter;
    wgpuInstanceRequestAdapter(instance, &options, info);
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;
    return finished ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    return event->type == SDL_EVENT_QUIT ? SDL_APP_FAILURE : SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate; (void)result;
    if (window) SDL_DestroyWindow(window);
    if (device) wgpuDeviceRelease(device);
    if (adapter) wgpuAdapterRelease(adapter);
    if (instance) wgpuInstanceRelease(instance);
}
