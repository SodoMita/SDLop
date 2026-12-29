/*
  SDLop - HarmonyOS / OpenHarmony Vulkan WSI (VK_OHOS_surface).

  Same shape as sdlop_android_vulkan.c: the entry points come from the loader
  SDL_vulkan.c already dlopen-ed, this file supplies only the platform surface
  create. Upstream's SDL_openharmonyvulkan.c (libsdl-org/SDL#16281) does the
  same, and also dlopens libvulkan.so itself - not needed here.

  What is not upstream's, and matters:

  - VK_OHOS_surface is extension number 588 and is **not ratified**, so its
    structure-type value is not in every Vulkan header. Declared locally, like
    the Android path declares its own, so the build does not depend on how new
    the SDK's vulkan-headers are.
  - VkSurfaceCreateInfoOHOS takes an OHNativeWindow * and the driver is expected
    to support VK_OHOS_native_buffer for the swapchain images. Maleoon (the
    Huawei GPU) has been reported to present black or lose GPU sync under this
    path on some devices (0ad-harmonyos), which is why the OpenGL ES backend is
    the first milestone for this driver and Vulkan is verified separately.

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_ohos_internal.h"

#include <string.h>

#define VK_SUCCESS 0
#define VK_ERROR_NATIVE_WINDOW_IN_USE_KHR (-1000000001)
/* VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_OHOS, from VK_OHOS_surface (ext 588):
 * 1000000000 + 1000 * (588 - 1). */
#define VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_OHOS 1000587000u

typedef struct VkSurfaceCreateInfoOHOS_
{
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    OHNativeWindow *window;
} VkSurfaceCreateInfoOHOS_;

typedef int32_t VkResult_;
typedef void *VkInstance_;
typedef VkResult_ (*PFN_vkCreateSurfaceOHOS_)(VkInstance_, const VkSurfaceCreateInfoOHOS_ *, const void *, uint64_t *);
typedef void *(*PFN_vkGetInstanceProcAddr_)(VkInstance_, const char *);

bool SDLOP_OHOS_Vulkan_CreateSurface(SDLop_VideoDevice *device, SDL_Window *window, void *instance,
                                     const void *allocator, Uint64 *surface)
{
    (void)device;
    /* Owned reference (see SDLOP_OHOS_GetWindowNativeWindow's contract):
     * released below, after vkCreateSurfaceOHOS returns. The window data's
     * own reference keeps the object alive for the VkSurface's lifetime;
     * this transient one only covers the create call, during which the
     * component could otherwise destroy the surface under us. */
    OHNativeWindow *native_window = SDLOP_OHOS_GetWindowNativeWindow(window);
    if (!native_window) {
        return SDL_SetError("ohos: no native window for Vulkan surface creation (the XComponent surface does not exist yet, usually because of backgrounding)");
    }

    SDL_FunctionPointer gipa_fp = SDL_Vulkan_GetVkGetInstanceProcAddr();
    if (!gipa_fp) {
        OH_NativeWindow_NativeObjectUnreference(native_window);
        return SDL_SetError("Vulkan loader not loaded");
    }
    PFN_vkGetInstanceProcAddr_ gipa = (PFN_vkGetInstanceProcAddr_)gipa_fp;
    PFN_vkCreateSurfaceOHOS_ create_surface =
        (PFN_vkCreateSurfaceOHOS_)gipa((VkInstance_)instance, "vkCreateSurfaceOHOS");
    if (!create_surface) {
        OH_NativeWindow_NativeObjectUnreference(native_window);
        return SDL_SetError("ohos: vkCreateSurfaceOHOS not available (loader or ICD without VK_OHOS_surface?)");
    }

    VkSurfaceCreateInfoOHOS_ ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_OHOS;
    ci.window = native_window;

    const VkResult_ res = create_surface((VkInstance_)instance, &ci, allocator, surface);
    OH_NativeWindow_NativeObjectUnreference(native_window);
    if (res != VK_SUCCESS) {
        if (res == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {
            return SDL_SetError("ohos: vkCreateSurfaceOHOS failed: native window in use (was the surface already given to another backend?)");
        }
        return SDL_SetError("ohos: vkCreateSurfaceOHOS failed: %d", (int)res);
    }
    return true;
}

const char *const *SDLOP_OHOS_Vulkan_GetInstanceExtensions(SDLop_VideoDevice *device, Uint32 *count)
{
    (void)device;
    static const char *const extensions[] = { "VK_KHR_surface", "VK_OHOS_surface" };
    if (count) {
        *count = (Uint32)SDL_arraysize(extensions);
    }
    return extensions;
}
