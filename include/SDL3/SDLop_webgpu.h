/*
  SDLop - browser WebGPU integration (no Emscripten).

  On the web (wasm32-wasi) build SDLop ships the full standard WebGPU C API in
  <webgpu/webgpu.h>, forwarded directly to the browser's navigator.gpu objects
  by web/webgpu.mjs (loaded automatically by web/sdlop.mjs).

  WebGPU works only in a browser that exposes navigator.gpu; there is no
  native desktop backend here and no Emscripten dependency.

  This header provides:
    * SDL_Window <-> WGPUSurface creation (GPUCanvasContext);
    * HTML canvas selector surface chaining for wgpuInstanceCreateSurface();
    * navigator.gpu availability and preferred canvas format queries;
    * the browser-specific WebGPU methods that are not part of cross-platform
      webgpu.h: GPUCanvasContext.getConfiguration(),
      GPUDevice.importExternalTexture(), and
      GPUQueue.copyExternalImageToTexture();
    * handle interoperability with host-page JavaScript objects.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef SDLop_webgpu_h_
#define SDLop_webgpu_h_

#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_video.h>
#include <webgpu/webgpu.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Extension WGPUSType values recognised by wgpuInstanceCreateSurface() on the
 * SDLop web target.
 */
#define SDLop_WGPUSType_SurfaceSourceCanvasHTMLSelector ((WGPUSType)0x00040000u)
#define SDLop_WGPUSType_SurfaceSourceCanvasHandle       ((WGPUSType)0x53440001u)

/**
 * Chain onto WGPUSurfaceDescriptor::nextInChain to create a WGPUSurface from a
 * CSS selector (e.g. "#canvas") via document.querySelector(selector).
 */
typedef struct SDLop_WGPUSurfaceSourceCanvasHTMLSelector
{
    WGPUChainedStruct chain;
    WGPUStringView selector;
} SDLop_WGPUSurfaceSourceCanvasHTMLSelector;

/**
 * Chain onto WGPUSurfaceDescriptor::nextInChain to create a WGPUSurface from an
 * SDLop web host canvas handle (prefer SDLop_WebGPUCreateSurface()).
 */
typedef struct SDLop_WGPUSurfaceSourceCanvasHandle
{
    WGPUChainedStruct chain;
    int32_t canvasHandle;
} SDLop_WGPUSurfaceSourceCanvasHandle;

/**
 * Descriptor for GPUDevice.importExternalTexture().
 *
 * `source` is an external JS object handle obtained from
 * SDLop_WebGPUQuerySelectorExternal() (e.g. a <video> element) or from
 * host.webgpu.internExternal(videoOrVideoFrame) in JavaScript.
 */
typedef struct SDLop_WGPUExternalTextureDescriptor
{
    WGPUStringView label;
    uint32_t source;
    WGPUPredefinedColorSpace colorSpace;
} SDLop_WGPUExternalTextureDescriptor;

/**
 * 2D integer origin for GPUQueue.copyExternalImageToTexture().
 */
typedef struct SDLop_WGPUOrigin2D
{
    uint32_t x;
    uint32_t y;
} SDLop_WGPUOrigin2D;

/**
 * Source image info for GPUQueue.copyExternalImageToTexture().
 *
 * `source` is an external JS object handle (ImageBitmap, ImageData,
 * HTMLImageElement, HTMLVideoElement, VideoFrame, HTMLCanvasElement, or
 * OffscreenCanvas) from SDLop_WebGPUGetWindowCanvasHandle(),
 * SDLop_WebGPUQuerySelectorExternal(), or host.webgpu.internExternal(obj).
 */
typedef struct SDLop_WGPUCopyExternalImageSourceInfo
{
    uint32_t source;
    SDLop_WGPUOrigin2D origin;
    WGPUBool flipY;
} SDLop_WGPUCopyExternalImageSourceInfo;

/**
 * Destination texture info for GPUQueue.copyExternalImageToTexture().
 */
typedef struct SDLop_WGPUCopyExternalImageDestInfo
{
    WGPUTexture texture;
    uint32_t mipLevel;
    WGPUOrigin3D origin;
    WGPUTextureAspect aspect;
    WGPUPredefinedColorSpace colorSpace;
    WGPUBool premultipliedAlpha;
} SDLop_WGPUCopyExternalImageDestInfo;

/**
 * Active configuration returned by GPUCanvasContext.getConfiguration().
 *
 * Free `viewFormats` with SDLop_WebGPUSurfaceConfigurationInfoFreeMembers()
 * once done. `device` is returned without adding a new reference (it matches
 * the device passed to wgpuSurfaceConfigure(), or NULL if unknown).
 */
typedef struct SDLop_WGPUSurfaceConfigurationInfo
{
    WGPUDevice device;
    WGPUTextureFormat format;
    WGPUTextureUsage usage;
    size_t viewFormatCount;
    WGPUTextureFormat *viewFormats;
    WGPUPredefinedColorSpace colorSpace;
    WGPUToneMappingMode toneMappingMode;
    WGPUCompositeAlphaMode alphaMode;
} SDLop_WGPUSurfaceConfigurationInfo;

#if defined(SDLOP_WEB) && SDLOP_WEB

/**
 * Return true when running inside a browser environment that exposes
 * navigator.gpu; false in Node or unsupported browsers.
 */
extern bool SDLop_WebGPUAvailable(void);

/**
 * Call navigator.gpu.getPreferredCanvasFormat() directly.
 * Returns WGPUTextureFormat_Undefined if WebGPU is unavailable.
 */
extern WGPUTextureFormat SDLop_WebGPUGetPreferredCanvasFormat(void);

/**
 * Create a WGPUSurface backed by the browser's GPUCanvasContext
 * (canvas.getContext("webgpu")) for an SDL_Window.
 *
 * A canvas cannot hold both a WebGL context and a WebGPU context at the same
 * time: do not pass SDL_WINDOW_OPENGL or call SDL_GetWindowSurface() on a
 * window used with WebGPU.
 *
 * Returned with ownership: release with wgpuSurfaceRelease().
 * Returns NULL (and sets SDL_GetError()) on failure.
 */
extern WGPUSurface SDLop_WebGPUCreateSurface(SDL_Window *window, WGPUInstance instance);

/**
 * Create a WGPUSurface for the canvas matched by a CSS selector
 * (e.g. "#canvas"). Returned with ownership; release with wgpuSurfaceRelease().
 */
extern WGPUSurface SDLop_WebGPUCreateSurfaceForSelector(WGPUInstance instance, const char *selector);

/**
 * Query GPUCanvasContext.getConfiguration() for `surface`.
 * Returns WGPUStatus_Success when configured, WGPUStatus_Error if unconfigured
 * or unsupported by the browser.
 */
extern WGPUStatus SDLop_WebGPUSurfaceGetConfiguration(WGPUSurface surface,
                                                      SDLop_WGPUSurfaceConfigurationInfo *out);

/**
 * Free member allocations produced by SDLop_WebGPUSurfaceGetConfiguration().
 */
extern void SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(SDLop_WGPUSurfaceConfigurationInfo info);

/**
 * Call GPUDevice.importExternalTexture() directly.
 * Returned with ownership; release with wgpuExternalTextureRelease().
 */
extern WGPUExternalTexture SDLop_WebGPUDeviceImportExternalTexture(
    WGPUDevice device,
    const SDLop_WGPUExternalTextureDescriptor *descriptor);

/**
 * Call GPUQueue.copyExternalImageToTexture() directly.
 */
extern void SDLop_WebGPUQueueCopyExternalImageToTexture(
    WGPUQueue queue,
    const SDLop_WGPUCopyExternalImageSourceInfo *source,
    const SDLop_WGPUCopyExternalImageDestInfo *destination,
    const WGPUExtent3D *copySize);

/**
 * Return an external JS object handle for an SDL_Window's <canvas> element
 * (suitable for SDLop_WebGPUQueueCopyExternalImageToTexture()). Release with
 * SDLop_WebGPUReleaseExternal() when finished. Returns 0 on failure.
 */
extern uint32_t SDLop_WebGPUGetWindowCanvasHandle(SDL_Window *window);

/**
 * Intern the DOM element matched by `selector` (document.querySelector) as an
 * external JS object handle (e.g. a <video>, <img>, or <canvas> element).
 * Release with SDLop_WebGPUReleaseExternal(). Returns 0 if not found.
 */
extern uint32_t SDLop_WebGPUQuerySelectorExternal(const char *selector);

/**
 * Release an external JS object handle previously obtained from
 * SDLop_WebGPUGetWindowCanvasHandle(), SDLop_WebGPUQuerySelectorExternal(),
 * or host.webgpu.internExternal().
 */
extern void SDLop_WebGPUReleaseExternal(uint32_t handle);

/**
 * Return the underlying host.webgpu numeric handle ID for any live WGPU*
 * object pointer (0 for NULL or pure-C objects such as WGPUInstance), for
 * direct interop with JavaScript via host.webgpu.getObject(id).
 */
extern uint32_t SDLop_WebGPUObjectHandle(const void *wgpu_object);

#else /* !SDLOP_WEB: browser-only stubs */

static inline bool SDLop_WebGPUAvailable(void)
{
    return false;
}

static inline WGPUTextureFormat SDLop_WebGPUGetPreferredCanvasFormat(void)
{
    return WGPUTextureFormat_Undefined;
}

static inline WGPUSurface SDLop_WebGPUCreateSurface(SDL_Window *window, WGPUInstance instance)
{
    (void)window;
    (void)instance;
    SDL_SetError("WebGPU is only supported in the browser (wasm32-wasi web build)");
    return NULL;
}

static inline WGPUSurface SDLop_WebGPUCreateSurfaceForSelector(WGPUInstance instance, const char *selector)
{
    (void)instance;
    (void)selector;
    SDL_SetError("WebGPU is only supported in the browser (wasm32-wasi web build)");
    return NULL;
}

static inline WGPUStatus SDLop_WebGPUSurfaceGetConfiguration(WGPUSurface surface,
                                                             SDLop_WGPUSurfaceConfigurationInfo *out)
{
    (void)surface;
    (void)out;
    return WGPUStatus_Error;
}

static inline void SDLop_WebGPUSurfaceConfigurationInfoFreeMembers(SDLop_WGPUSurfaceConfigurationInfo info)
{
    (void)info;
}

static inline WGPUExternalTexture SDLop_WebGPUDeviceImportExternalTexture(
    WGPUDevice device,
    const SDLop_WGPUExternalTextureDescriptor *descriptor)
{
    (void)device;
    (void)descriptor;
    return NULL;
}

static inline void SDLop_WebGPUQueueCopyExternalImageToTexture(
    WGPUQueue queue,
    const SDLop_WGPUCopyExternalImageSourceInfo *source,
    const SDLop_WGPUCopyExternalImageDestInfo *destination,
    const WGPUExtent3D *copySize)
{
    (void)queue;
    (void)source;
    (void)destination;
    (void)copySize;
}

static inline uint32_t SDLop_WebGPUGetWindowCanvasHandle(SDL_Window *window)
{
    (void)window;
    return 0;
}

static inline uint32_t SDLop_WebGPUQuerySelectorExternal(const char *selector)
{
    (void)selector;
    return 0;
}

static inline void SDLop_WebGPUReleaseExternal(uint32_t handle)
{
    (void)handle;
}

static inline uint32_t SDLop_WebGPUObjectHandle(const void *wgpu_object)
{
    (void)wgpu_object;
    return 0;
}

#endif /* SDLOP_WEB */

#ifdef __cplusplus
}
#endif

#endif /* SDLop_webgpu_h_ */
