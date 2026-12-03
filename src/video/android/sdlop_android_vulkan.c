/*
  SDLop - Android Vulkan WSI (VK_KHR_android_surface).

  Mirrors sdlop_x11_vulkan.c's shape: entry points come from the loader
  SDL_vulkan.c already dlopen-ed (libvulkan.so on Android), this file only
  supplies the platform-specific surface-create call. Logic matches
  upstream SDL3's Android_Vulkan_CreateSurface (SDL_androidvulkan.c, zlib
  licensed).

  Portions Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org> (SDL3).
  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include "sdlop_android_internal.h"

#define VK_SUCCESS 0
#define VK_ERROR_NATIVE_WINDOW_IN_USE_KHR (-1000000001)
#define VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR 1000008000

typedef struct VkAndroidSurfaceCreateInfoKHR_
{
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    struct ANativeWindow *window;
} VkAndroidSurfaceCreateInfoKHR_;

typedef int32_t VkResult_;
typedef void *VkInstance_;
typedef VkResult_ (*PFN_vkCreateAndroidSurfaceKHR_)(VkInstance_, const VkAndroidSurfaceCreateInfoKHR_ *, const void *, uint64_t *);
typedef void *(*PFN_vkGetInstanceProcAddr_)(VkInstance_, const char *);

bool SDLOP_Android_Vulkan_CreateSurface(SDLop_VideoDevice *device, SDL_Window *window, void *instance,
                                        const void *allocator, Uint64 *surface)
{
    (void)device;
    ANativeWindow *native_window = SDLOP_Android_GetWindowNativeWindow(window);
    if (!native_window) {
        return SDL_SetError("Android native window is not available for surface creation, usually because of backgrounding");
    }

    SDL_FunctionPointer gipa_fp = SDL_Vulkan_GetVkGetInstanceProcAddr();
    if (!gipa_fp) {
        return SDL_SetError("Vulkan loader not loaded");
    }
    PFN_vkGetInstanceProcAddr_ gipa = (PFN_vkGetInstanceProcAddr_)gipa_fp;
    PFN_vkCreateAndroidSurfaceKHR_ create_surface =
        (PFN_vkCreateAndroidSurfaceKHR_)gipa((VkInstance_)instance, "vkCreateAndroidSurfaceKHR");
    if (!create_surface) {
        return SDL_SetError("vkCreateAndroidSurfaceKHR not available (missing VK_KHR_android_surface?)");
    }

    VkAndroidSurfaceCreateInfoKHR_ ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    ci.window = native_window;

    VkResult_ res = create_surface((VkInstance_)instance, &ci, allocator, surface);
    if (res != VK_SUCCESS) {
        if (res == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {
            return SDL_SetError("vkCreateAndroidSurfaceKHR failed: native window in use, was the window created with SDL_WINDOW_VULKAN?");
        }
        return SDL_SetError("vkCreateAndroidSurfaceKHR failed: %d", (int)res);
    }
    return true;
}

const char *const *SDLOP_Android_Vulkan_GetInstanceExtensions(SDLop_VideoDevice *device, Uint32 *count)
{
    (void)device;
    static const char *const extensions[] = { "VK_KHR_surface", "VK_KHR_android_surface" };
    if (count) {
        *count = (Uint32)SDL_arraysize(extensions);
    }
    return extensions;
}
