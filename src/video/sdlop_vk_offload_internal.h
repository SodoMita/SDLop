/* SDLop - shared Vulkan-offload types/state across the split TUs
 * (sdlop_vk_offload.c, _track, _stage, _wrap). The minimal Vulkan
 * definitions live here so no vulkan.h is needed anywhere. */
#ifndef sdlop_vk_offload_internal_h_
#define sdlop_vk_offload_internal_h_

#include "sdlop_vk_offload.h"
#include "sdlop_gpu_select.h"

#ifdef SDLop_VIDEO_WAYLAND
#include "wayland/sdlop_wayland_internal.h"
#endif

#include <stdlib.h>
#include <string.h>
#if !defined(_MSC_VER) /* MSVC has no <strings.h>; the build force-includes sdlop_msvc_compat.h */
#include <strings.h>
#endif


/* Minimal Vulkan definitions (no vulkan.h required)                   */
/* ------------------------------------------------------------------ */

#define VK_SUCCESS 0
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_TRUE 1u
#define VK_FALSE 0u
#define VK_MAX_EXTENSION_NAME_SIZE 256
#define VK_API_VERSION_1_0 (1u << 22)
#define VK_QUEUE_FAMILY_IGNORED (~0u)
#define VK_WHOLE_SIZE (~(uint64_t)0)

#define VK_QUEUE_GRAPHICS_BIT 0x00000001u
#define VK_QUEUE_COMPUTE_BIT 0x00000002u
#define VK_QUEUE_TRANSFER_BIT 0x00000004u

#define VK_PHYSICAL_DEVICE_TYPE_OTHER 0
#define VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU 1
#define VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU 2
#define VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU 3
#define VK_PHYSICAL_DEVICE_TYPE_CPU 4

#define VK_FORMAT_R8G8B8A8_UNORM 37
#define VK_FORMAT_R8G8B8A8_SRGB 43
#define VK_FORMAT_B8G8R8A8_UNORM 44
#define VK_FORMAT_B8G8R8A8_SRGB 50
#define VK_COLOR_SPACE_SRGB_NONLINEAR_KHR 0

#define VK_IMAGE_USAGE_TRANSFER_SRC_BIT 0x00000001u
#define VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT 0x00000010u
#define VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT 0x00000001u
#define VK_PRESENT_MODE_FIFO_KHR 2u
#define VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO 14u
#define VK_IMAGE_TYPE_2D 1u
#define VK_IMAGE_TILING_OPTIMAL 0u
#define VK_IMAGE_LAYOUT_UNDEFINED 0u
#define VK_SAMPLE_COUNT_1_BIT 0x00000001u
#define VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL 6u
#define VK_IMAGE_LAYOUT_PRESENT_SRC_KHR 1000001002u

#define VK_IMAGE_ASPECT_COLOR_BIT 0x00000001u
#define VK_BUFFER_USAGE_TRANSFER_DST_BIT 0x00000002u
#define VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT 0x00000002u
#define VK_MEMORY_PROPERTY_HOST_COHERENT_BIT 0x00000004u

#define VK_ACCESS_TRANSFER_READ_BIT 0x00000800u
#define VK_ACCESS_TRANSFER_WRITE_BIT 0x00001000u
#define VK_ACCESS_HOST_READ_BIT 0x00002000u
#define VK_ACCESS_MEMORY_READ_BIT 0x00008000u
#define VK_ACCESS_MEMORY_WRITE_BIT 0x00010000u
#define VK_PIPELINE_STAGE_TRANSFER_BIT 0x00001000u
#define VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT 0x00002000u
#define VK_PIPELINE_STAGE_HOST_BIT 0x00004000u
#define VK_PIPELINE_STAGE_ALL_COMMANDS_BIT 0x00010000u

#define VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT 0x00000002u
#define VK_COMMAND_BUFFER_LEVEL_PRIMARY 0u
#define VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT 0x00000001u
#define VK_SHARING_MODE_EXCLUSIVE 0u
#define VK_SHARING_MODE_CONCURRENT 1u

#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0u
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1u
#define VK_STRUCTURE_TYPE_SUBMIT_INFO 4u
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO 5u
#define VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE 6u
#define VK_STRUCTURE_TYPE_FENCE_CREATE_INFO 8u
#define VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO 9u
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO 12u
#define VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO 39u
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO 40u
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO 42u
#define VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER 45u
#define VK_STRUCTURE_TYPE_MEMORY_BARRIER 46u
#define VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR 1000002001u
#define VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT 1000256000u

#define VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR 0x00000001u
#define VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR 0x00000001u
#define VK_VENDOR_ID_NVIDIA 0x10deu

typedef int32_t VkResult_;
typedef uint32_t VkFlags_;
typedef uint32_t VkBool32_;
typedef uint64_t VkDeviceSize_;
typedef void *VkInstance_;
typedef void *VkPhysicalDevice_;
typedef void *VkDevice_;
typedef void *VkQueue_;
typedef void *VkCommandBuffer_;
typedef uint64_t VkSurfaceKHR_;
typedef uint64_t VkSwapchainKHR_;
typedef uint64_t VkImage_;
typedef uint64_t VkBuffer_;
typedef uint64_t VkDeviceMemory_;
typedef uint64_t VkCommandPool_;
typedef uint64_t VkFence_;
typedef uint64_t VkSemaphore_;

typedef struct VkExtent2D_ {
    uint32_t width;
    uint32_t height;
} VkExtent2D_;

typedef struct VkOffset2D_ {
    int32_t x;
    int32_t y;
} VkOffset2D_;

typedef struct VkExtent3D_ {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
} VkExtent3D_;

typedef struct VkOffset3D_ {
    int32_t x;
    int32_t y;
    int32_t z;
} VkOffset3D_;

typedef struct VkExtensionProperties_ {
    char extensionName[VK_MAX_EXTENSION_NAME_SIZE];
    uint32_t specVersion;
} VkExtensionProperties_;

typedef union VkPhysicalDevicePropertiesBuf_ {
    uint64_t alignment;
    unsigned char bytes[4096];
} VkPhysicalDevicePropertiesBuf_;

typedef struct VkApplicationInfo_ {
    uint32_t sType;
    const void *pNext;
    const char *pApplicationName;
    uint32_t applicationVersion;
    const char *pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo_;

typedef struct VkInstanceCreateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    const VkApplicationInfo_ *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo_;

typedef struct VkDeviceQueueCreateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float *pQueuePriorities;
} VkDeviceQueueCreateInfo_;

typedef struct VkDeviceCreateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfo_ *pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} VkDeviceCreateInfo_;

typedef struct VkHeadlessSurfaceCreateInfoEXT_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
} VkHeadlessSurfaceCreateInfoEXT_;

typedef struct VkSurfaceCapabilitiesKHR_ {
    uint32_t minImageCount;
    uint32_t maxImageCount;
    VkExtent2D_ currentExtent;
    VkExtent2D_ minImageExtent;
    VkExtent2D_ maxImageExtent;
    uint32_t maxImageArrayLayers;
    VkFlags_ supportedTransforms;
    uint32_t currentTransform;
    VkFlags_ supportedCompositeAlpha;
    VkFlags_ supportedUsageFlags;
} VkSurfaceCapabilitiesKHR_;

typedef struct VkSurfaceFormatKHR_ {
    uint32_t format;
    uint32_t colorSpace;
} VkSurfaceFormatKHR_;

typedef struct VkSwapchainCreateInfoKHR_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    VkSurfaceKHR_ surface;
    uint32_t minImageCount;
    uint32_t imageFormat;
    uint32_t imageColorSpace;
    VkExtent2D_ imageExtent;
    uint32_t imageArrayLayers;
    VkFlags_ imageUsage;
    uint32_t imageSharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t preTransform;
    uint32_t compositeAlpha;
    uint32_t presentMode;
    VkBool32_ clipped;
    VkSwapchainKHR_ oldSwapchain;
} VkSwapchainCreateInfoKHR_;

typedef struct VkPresentInfoKHR_ {
    uint32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore_ *pWaitSemaphores;
    uint32_t swapchainCount;
    const VkSwapchainKHR_ *pSwapchains;
    const uint32_t *pImageIndices;
    VkResult_ *pResults;
} VkPresentInfoKHR_;

typedef struct VkPhysicalDeviceMemoryProperties_ {
    uint32_t memoryTypeCount;
    struct {
        VkFlags_ propertyFlags;
        uint32_t heapIndex;
    } memoryTypes[32];
    uint32_t memoryHeapCount;
    struct {
        VkDeviceSize_ size;
        VkFlags_ flags;
    } memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties_;

typedef struct VkMemoryRequirements_ {
    VkDeviceSize_ size;
    VkDeviceSize_ alignment;
    uint32_t memoryTypeBits;
} VkMemoryRequirements_;

typedef struct VkBufferCreateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    VkDeviceSize_ size;
    VkFlags_ usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo_;

typedef struct VkMemoryAllocateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkDeviceSize_ allocationSize;
    uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo_;

typedef struct VkImageCreateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    uint32_t imageType;
    uint32_t format;
    VkExtent3D_ extent;
    uint32_t mipLevels;
    uint32_t arrayLayers;
    uint32_t samples;
    uint32_t tiling;
    VkFlags_ usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t initialLayout;
} VkImageCreateInfo_;

typedef struct VkMappedMemoryRange_ {
    uint32_t sType;
    const void *pNext;
    VkDeviceMemory_ memory;
    VkDeviceSize_ offset;
    VkDeviceSize_ size;
} VkMappedMemoryRange_;

typedef struct VkMemoryBarrier_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ srcAccessMask;
    VkFlags_ dstAccessMask;
} VkMemoryBarrier_;

typedef struct VkCommandPoolCreateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    uint32_t queueFamilyIndex;
} VkCommandPoolCreateInfo_;

typedef struct VkCommandBufferAllocateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkCommandPool_ commandPool;
    uint32_t level;
    uint32_t commandBufferCount;
} VkCommandBufferAllocateInfo_;

typedef struct VkCommandBufferBeginInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    const void *pInheritanceInfo;
} VkCommandBufferBeginInfo_;

typedef struct VkImageSubresourceRange_ {
    VkFlags_ aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceRange_;

typedef struct VkImageMemoryBarrier_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ srcAccessMask;
    VkFlags_ dstAccessMask;
    uint32_t oldLayout;
    uint32_t newLayout;
    uint32_t srcQueueFamilyIndex;
    uint32_t dstQueueFamilyIndex;
    VkImage_ image;
    VkImageSubresourceRange_ subresourceRange;
} VkImageMemoryBarrier_;

typedef struct VkImageSubresourceLayers_ {
    VkFlags_ aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceLayers_;

typedef struct VkBufferImageCopy_ {
    VkDeviceSize_ bufferOffset;
    uint32_t bufferRowLength;
    uint32_t bufferImageHeight;
    VkImageSubresourceLayers_ imageSubresource;
    VkOffset3D_ imageOffset;
    VkExtent3D_ imageExtent;
} VkBufferImageCopy_;

typedef struct VkSubmitInfo_ {
    uint32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore_ *pWaitSemaphores;
    const VkFlags_ *pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer_ *pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const VkSemaphore_ *pSignalSemaphores;
} VkSubmitInfo_;

typedef struct VkFenceCreateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
} VkFenceCreateInfo_;

typedef struct VkSemaphoreCreateInfo_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
} VkSemaphoreCreateInfo_;

typedef struct VkQueueFamilyProperties_ {
    VkFlags_ queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    VkExtent3D_ minImageTransferGranularity;
} VkQueueFamilyProperties_;

typedef struct VkDeviceQueueInfo2_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    uint32_t queueFamilyIndex;
    uint32_t queueIndex;
} VkDeviceQueueInfo2_;

typedef uint64_t VkDisplayKHR_;
typedef uint64_t VkDisplayModeKHR_;

typedef struct VkDisplayPropertiesKHR_ {
    VkDisplayKHR_ display;
    const char *displayName;
    VkExtent2D_ physicalDimensions;
    VkExtent2D_ physicalResolution;
    VkFlags_ supportedTransforms;
    VkBool32_ planeReorderPossible;
    VkBool32_ persistentContent;
} VkDisplayPropertiesKHR_;

typedef struct VkDisplayModeParametersKHR_ {
    VkExtent2D_ visibleRegion;
    uint32_t refreshRate;
} VkDisplayModeParametersKHR_;

typedef struct VkDisplayModePropertiesKHR_ {
    VkDisplayModeKHR_ displayMode;
    VkDisplayModeParametersKHR_ parameters;
} VkDisplayModePropertiesKHR_;

typedef struct VkDisplayPlanePropertiesKHR_ {
    VkDisplayKHR_ currentDisplay;
    uint32_t currentStackIndex;
} VkDisplayPlanePropertiesKHR_;

typedef struct VkDisplayPlaneCapabilitiesKHR_ {
    VkFlags_ supportedAlpha;
    VkOffset2D_ minSrcPosition;
    VkOffset2D_ maxSrcPosition;
    VkExtent2D_ minSrcExtent;
    VkExtent2D_ maxSrcExtent;
    VkOffset2D_ minDstPosition;
    VkOffset2D_ maxDstPosition;
    VkExtent2D_ minDstExtent;
    VkExtent2D_ maxDstExtent;
} VkDisplayPlaneCapabilitiesKHR_;

typedef struct VkDisplaySurfaceCreateInfoKHR_ {
    uint32_t sType;
    const void *pNext;
    VkFlags_ flags;
    VkDisplayModeKHR_ displayMode;
    uint32_t planeIndex;
    uint32_t planeStackIndex;
    uint32_t transform;
    float globalAlpha;
    uint32_t alphaMode;
    VkExtent2D_ imageExtent;
} VkDisplaySurfaceCreateInfoKHR_;

typedef void (*PFN_vkVoid_)(void);
#define VK_CAST(T, fn) ((T)(uintptr_t)(fn))
#define VK_VOID(fn) ((PFN_vkVoid_)(uintptr_t)(fn))
typedef PFN_vkVoid_ (*PFN_vkGetInstanceProcAddr_)(VkInstance_, const char *);
typedef PFN_vkVoid_ (*PFN_vkGetDeviceProcAddr_)(VkDevice_, const char *);
typedef VkResult_ (*PFN_vkEnumerateInstanceExtensionProperties_)(const char *, uint32_t *, VkExtensionProperties_ *);
typedef VkResult_ (*PFN_vkCreateInstance_)(const VkInstanceCreateInfo_ *, const void *, VkInstance_ *);
typedef void (*PFN_vkDestroyInstance_)(VkInstance_, const void *);
typedef VkResult_ (*PFN_vkEnumeratePhysicalDevices_)(VkInstance_, uint32_t *, VkPhysicalDevice_ *);
typedef void (*PFN_vkGetPhysicalDeviceProperties_)(VkPhysicalDevice_, VkPhysicalDevicePropertiesBuf_ *);
typedef void (*PFN_vkGetPhysicalDeviceQueueFamilyProperties_)(VkPhysicalDevice_, uint32_t *, VkQueueFamilyProperties_ *);
typedef void (*PFN_vkGetPhysicalDeviceMemoryProperties_)(VkPhysicalDevice_, VkPhysicalDeviceMemoryProperties_ *);
typedef VkResult_ (*PFN_vkGetPhysicalDeviceDisplayPropertiesKHR_)(VkPhysicalDevice_, uint32_t *, VkDisplayPropertiesKHR_ *);
typedef VkResult_ (*PFN_vkGetDisplayModePropertiesKHR_)(VkPhysicalDevice_, VkDisplayKHR_, uint32_t *, VkDisplayModePropertiesKHR_ *);
typedef VkResult_ (*PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR_)(VkPhysicalDevice_, uint32_t *, VkDisplayPlanePropertiesKHR_ *);
typedef VkResult_ (*PFN_vkGetDisplayPlaneSupportedDisplaysKHR_)(VkPhysicalDevice_, uint32_t, uint32_t *, VkDisplayKHR_ *);
typedef VkResult_ (*PFN_vkGetDisplayPlaneCapabilitiesKHR_)(VkPhysicalDevice_, VkDisplayModeKHR_, uint32_t, VkDisplayPlaneCapabilitiesKHR_ *);
typedef VkResult_ (*PFN_vkCreateDisplayPlaneSurfaceKHR_)(VkInstance_, const VkDisplaySurfaceCreateInfoKHR_ *, const void *, VkSurfaceKHR_ *);
typedef void (*PFN_vkDestroySurfaceKHR_)(VkInstance_, VkSurfaceKHR_, const void *);
typedef VkResult_ (*PFN_vkEnumerateDeviceExtensionProperties_)(VkPhysicalDevice_, const char *, uint32_t *, VkExtensionProperties_ *);
typedef VkResult_ (*PFN_vkGetPhysicalDeviceSurfaceSupportKHR_)(VkPhysicalDevice_, uint32_t, VkSurfaceKHR_, VkBool32_ *);
typedef VkResult_ (*PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR_)(VkPhysicalDevice_, VkSurfaceKHR_, VkSurfaceCapabilitiesKHR_ *);
typedef VkResult_ (*PFN_vkGetPhysicalDeviceSurfaceFormatsKHR_)(VkPhysicalDevice_, VkSurfaceKHR_, uint32_t *, VkSurfaceFormatKHR_ *);
typedef VkResult_ (*PFN_vkGetPhysicalDeviceSurfacePresentModesKHR_)(VkPhysicalDevice_, VkSurfaceKHR_, uint32_t *, uint32_t *);
typedef VkResult_ (*PFN_vkCreateHeadlessSurfaceEXT_)(VkInstance_, const VkHeadlessSurfaceCreateInfoEXT_ *, const void *, VkSurfaceKHR_ *);
typedef VkResult_ (*PFN_vkCreateDevice_)(VkPhysicalDevice_, const VkDeviceCreateInfo_ *, const void *, VkDevice_ *);
typedef void (*PFN_vkDestroyDevice_)(VkDevice_, const void *);
typedef void (*PFN_vkGetDeviceQueue_)(VkDevice_, uint32_t, uint32_t, VkQueue_ *);
typedef void (*PFN_vkGetDeviceQueue2_)(VkDevice_, const VkDeviceQueueInfo2_ *, VkQueue_ *);
typedef VkResult_ (*PFN_vkCreateSwapchainKHR_)(VkDevice_, const VkSwapchainCreateInfoKHR_ *, const void *, VkSwapchainKHR_ *);
typedef VkResult_ (*PFN_vkCreateImage_)(VkDevice_, const VkImageCreateInfo_ *, const void *, VkImage_ *);
typedef void (*PFN_vkDestroyImage_)(VkDevice_, VkImage_, const void *);
typedef void (*PFN_vkGetImageMemoryRequirements_)(VkDevice_, VkImage_, VkMemoryRequirements_ *);
typedef VkResult_ (*PFN_vkAcquireNextImageKHR_)(VkDevice_, VkSwapchainKHR_, uint64_t, VkSemaphore_, VkFence_, uint32_t *);
typedef void (*PFN_vkDestroySwapchainKHR_)(VkDevice_, VkSwapchainKHR_, const void *);
typedef VkResult_ (*PFN_vkGetSwapchainImagesKHR_)(VkDevice_, VkSwapchainKHR_, uint32_t *, VkImage_ *);
typedef VkResult_ (*PFN_vkQueuePresentKHR_)(VkQueue_, const VkPresentInfoKHR_ *);
typedef VkResult_ (*PFN_vkCreateBuffer_)(VkDevice_, const VkBufferCreateInfo_ *, const void *, VkBuffer_ *);
typedef void (*PFN_vkDestroyBuffer_)(VkDevice_, VkBuffer_, const void *);
typedef void (*PFN_vkGetBufferMemoryRequirements_)(VkDevice_, VkBuffer_, VkMemoryRequirements_ *);
typedef VkResult_ (*PFN_vkAllocateMemory_)(VkDevice_, const VkMemoryAllocateInfo_ *, const void *, VkDeviceMemory_ *);
typedef void (*PFN_vkFreeMemory_)(VkDevice_, VkDeviceMemory_, const void *);
typedef VkResult_ (*PFN_vkBindBufferMemory_)(VkDevice_, VkBuffer_, VkDeviceMemory_, VkDeviceSize_);
typedef VkResult_ (*PFN_vkBindImageMemory_)(VkDevice_, VkImage_, VkDeviceMemory_, VkDeviceSize_);
typedef VkResult_ (*PFN_vkMapMemory_)(VkDevice_, VkDeviceMemory_, VkDeviceSize_, VkDeviceSize_, VkFlags_, void **);
typedef void (*PFN_vkUnmapMemory_)(VkDevice_, VkDeviceMemory_);
typedef VkResult_ (*PFN_vkInvalidateMappedMemoryRanges_)(VkDevice_, uint32_t, const VkMappedMemoryRange_ *);
typedef VkResult_ (*PFN_vkCreateCommandPool_)(VkDevice_, const VkCommandPoolCreateInfo_ *, const void *, VkCommandPool_ *);
typedef void (*PFN_vkDestroyCommandPool_)(VkDevice_, VkCommandPool_, const void *);
typedef VkResult_ (*PFN_vkAllocateCommandBuffers_)(VkDevice_, const VkCommandBufferAllocateInfo_ *, VkCommandBuffer_ *);
typedef VkResult_ (*PFN_vkResetCommandBuffer_)(VkCommandBuffer_, VkFlags_);
typedef VkResult_ (*PFN_vkBeginCommandBuffer_)(VkCommandBuffer_, const VkCommandBufferBeginInfo_ *);
typedef VkResult_ (*PFN_vkEndCommandBuffer_)(VkCommandBuffer_);
typedef void (*PFN_vkCmdPipelineBarrier_)(VkCommandBuffer_, VkFlags_, VkFlags_, VkFlags_, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier_ *);
typedef void (*PFN_vkCmdCopyImageToBuffer_)(VkCommandBuffer_, VkImage_, uint32_t, VkBuffer_, uint32_t, const VkBufferImageCopy_ *);
typedef VkResult_ (*PFN_vkCreateFence_)(VkDevice_, const VkFenceCreateInfo_ *, const void *, VkFence_ *);
typedef void (*PFN_vkDestroyFence_)(VkDevice_, VkFence_, const void *);
typedef VkResult_ (*PFN_vkResetFences_)(VkDevice_, uint32_t, const VkFence_ *);
typedef VkResult_ (*PFN_vkWaitForFences_)(VkDevice_, uint32_t, const VkFence_ *, VkBool32_, uint64_t);
typedef VkResult_ (*PFN_vkCreateSemaphore_)(VkDevice_, const VkSemaphoreCreateInfo_ *, const void *, VkSemaphore_ *);
typedef void (*PFN_vkDestroySemaphore_)(VkDevice_, VkSemaphore_, const void *);
typedef VkResult_ (*PFN_vkQueueSubmit_)(VkQueue_, uint32_t, const VkSubmitInfo_ *, VkFence_);

/* ------------------------------------------------------------------ */
/* Tracking tables & state                                             */
/* ------------------------------------------------------------------ */

typedef struct TrackedSurface
{
    VkSurfaceKHR_ surface;
    VkInstance_ instance;
    SDL_Window *window;
    struct TrackedSurface *next;
} TrackedSurface;

typedef struct TrackedPhysicalDevice
{
    VkPhysicalDevice_ gpu;
    VkInstance_ instance;
    struct TrackedPhysicalDevice *next;
} TrackedPhysicalDevice;

typedef struct TrackedQueue
{
    VkQueue_ queue;
    uint32_t family;
    struct TrackedQueue *next;
} TrackedQueue;

typedef struct TrackedDevice
{
    VkDevice_ device;
    VkInstance_ instance;
    VkPhysicalDevice_ gpu;
    uint32_t *qf_flags;
    uint32_t qf_count;
    uint32_t transfer_qf;
    bool has_transfer_qf;
    VkQueue_ transfer_queue;
    TrackedQueue *queues;

    PFN_vkGetDeviceProcAddr_ real_gdpa;
    PFN_vkDestroyDevice_ real_destroy_device;
    PFN_vkGetDeviceQueue_ real_get_device_queue;
    PFN_vkGetDeviceQueue2_ real_get_device_queue2;
    PFN_vkCreateSwapchainKHR_ real_create_swapchain;
    PFN_vkDestroySwapchainKHR_ real_destroy_swapchain;
    PFN_vkGetSwapchainImagesKHR_ real_get_swapchain_images;
    PFN_vkQueuePresentKHR_ real_queue_present;
    PFN_vkAcquireNextImageKHR_ real_acquire_next_image;

    PFN_vkCreateImage_ p_create_image;
    PFN_vkDestroyImage_ p_destroy_image;
    PFN_vkGetImageMemoryRequirements_ p_get_image_mem_req;
    PFN_vkBindImageMemory_ p_bind_image_mem;

    PFN_vkCreateBuffer_ p_create_buffer;
    PFN_vkDestroyBuffer_ p_destroy_buffer;
    PFN_vkGetBufferMemoryRequirements_ p_get_buf_mem_req;
    PFN_vkAllocateMemory_ p_alloc_mem;
    PFN_vkFreeMemory_ p_free_mem;
    PFN_vkBindBufferMemory_ p_bind_buf_mem;
    PFN_vkMapMemory_ p_map_mem;
    PFN_vkUnmapMemory_ p_unmap_mem;
    PFN_vkInvalidateMappedMemoryRanges_ p_invalidate_mapped_ranges;
    PFN_vkCreateCommandPool_ p_create_cmd_pool;
    PFN_vkDestroyCommandPool_ p_destroy_cmd_pool;
    PFN_vkAllocateCommandBuffers_ p_alloc_cmd_bufs;
    PFN_vkResetCommandBuffer_ p_reset_cmd_buf;
    PFN_vkBeginCommandBuffer_ p_begin_cmd_buf;
    PFN_vkEndCommandBuffer_ p_end_cmd_buf;
    PFN_vkCmdPipelineBarrier_ p_cmd_barrier;
    PFN_vkCmdCopyImageToBuffer_ p_cmd_copy_img_to_buf;
    PFN_vkCreateFence_ p_create_fence;
    PFN_vkDestroyFence_ p_destroy_fence;
    PFN_vkResetFences_ p_reset_fences;
    PFN_vkWaitForFences_ p_wait_fences;
    PFN_vkCreateSemaphore_ p_create_sem;
    PFN_vkDestroySemaphore_ p_destroy_sem;
    PFN_vkQueueSubmit_ p_queue_submit;

    struct TrackedDevice *next;
} TrackedDevice;

typedef struct TrackedSwapchain
{
    VkSwapchainKHR_ swapchain;
    TrackedDevice *dev;
    SDL_Window *window;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t sharing_mode;
    bool concurrent_has_transfer_qf;
    VkImage_ *images;
    VkDeviceMemory_ *image_mem;
    uint32_t image_count;
    uint32_t acquire_index;
    bool emulated; /* true: images are ours, no driver swapchain exists */

    /* Lazy readback staging state */
    bool staging_init;
    bool staging_failed;
    bool staging_coherent;
    VkBuffer_ staging_buf;
    VkDeviceMemory_ staging_mem;
    VkDeviceSize_ staging_size;
    void *staging_mapped;
    uint32_t cmd_pool_qf;
    VkCommandPool_ cmd_pool;
    VkCommandBuffer_ cmd_buf;
    VkFence_ fence;
    /* A binary semaphore passed to vkQueuePresentKHR may only be signalled
     * again once the presented image has been re-acquired. Keep one per image
     * instead of rotating a single one on every present. */
    VkSemaphore_ *readback_sems;
    uint32_t readback_sem_count;

    /* Cross-family QFOT state (used only when present queue cannot transfer) */
    uint32_t pres_cmd_pool_qf;
    VkCommandPool_ pres_cmd_pool;
    VkCommandBuffer_ pres_rel_cb;
    VkCommandBuffer_ pres_acq_cb;
    VkSemaphore_ qfot_rel_sem;
    VkSemaphore_ qfot_acq_sem;

    struct TrackedSwapchain *next;
} TrackedSwapchain;

typedef struct SDLOP_VkOffloadState
{
    PFN_vkGetInstanceProcAddr_ real_gipa;
    VkInstance_ instance;
    bool active;
    bool probed;
    SDLOP_VulkanOffloadPolicy cached_policy;
    const SDLop_VideoDevice *cached_video;
    bool cached_decision;

    TrackedSurface *surfaces;
    TrackedPhysicalDevice *gpus;
    TrackedDevice *devices;
    TrackedSwapchain *swapchains;
} SDLOP_VkOffloadState;
extern SDLOP_VkOffloadState vk_offload;
extern const char *const vk_offload_extensions[];

void track_gpu_instance(VkPhysicalDevice_ gpu, VkInstance_ instance);
VkInstance_ resolve_instance_for_gpu(VkPhysicalDevice_ gpu);
void untrack_gpus_for_instance(VkInstance_ instance);
bool is_hardware_device_type(uint32_t device_type);
uint32_t query_gpu_device_type(PFN_vkGetInstanceProcAddr_ gipa, VkInstance_ instance, VkPhysicalDevice_ gpu);
bool resolve_device_list(VkInstance_ instance, VkPhysicalDevice_ *devs, char (*names)[160], uint32_t *count_io);
TrackedSurface *find_surface(VkSurfaceKHR_ s);
TrackedDevice *find_device(VkDevice_ d);
TrackedSwapchain *find_swapchain(VkSwapchainKHR_ sc);
void track_device_queue(TrackedDevice *td, VkQueue_ queue, uint32_t family);
bool find_device_queue_family(TrackedDevice *td, VkQueue_ queue, uint32_t *family_out);
bool is_transfer_capable_flags(uint32_t qflags);
bool ensure_readback_sems(TrackedSwapchain *sc);
void destroy_swapchain_staging(TrackedSwapchain *ts);
void free_tracked_swapchain(TrackedSwapchain *ts);
int find_device_mem_type(TrackedDevice *dev, uint32_t type_bits);
VkQueue_ pick_acquire_queue(TrackedDevice *d);
const char *query_gpu_name(PFN_vkGetInstanceProcAddr_ gipa, VkInstance_ instance, VkPhysicalDevice_ gpu, char *scratch, size_t scratch_len);
bool readback_swapchain_to_window_fb(TrackedSwapchain *sc, uint32_t image_index, VkQueue_ present_queue,
                                     uint32_t in_wait_count, const VkSemaphore_ *in_wait_sems, VkSemaphore_ *out_sem);


/* wrapped entry points (sdlop_vk_offload_swapchain.c) */
VkResult_ wrap_vkEnumeratePhysicalDevices(VkInstance_ instance,
                                                 uint32_t *pPhysicalDeviceCount,
                                                 VkPhysicalDevice_ *pPhysicalDevices);
VkResult_ wrap_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice_ gpu,
                                                                  VkSurfaceKHR_ surface,
                                                                  VkSurfaceCapabilitiesKHR_ *pCapabilities);
void wrap_vkDestroySwapchainKHR(VkDevice_ device,
                                       VkSwapchainKHR_ swapchain,
                                       const void *pAllocator);
VkResult_ wrap_vkQueuePresentKHR(VkQueue_ queue, const VkPresentInfoKHR_ *pPresentInfo);
void wrap_vkGetDeviceQueue2(VkDevice_ device,
                                   const VkDeviceQueueInfo2_ *pQueueInfo,
                                   VkQueue_ *pQueue);

VkResult_ wrap_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice_ gpu,
                                                             uint32_t queueFamilyIndex,
                                                             VkSurfaceKHR_ surface,
                                                             VkBool32_ *pSupported);
VkResult_ wrap_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice_ gpu,
                                                             VkSurfaceKHR_ surface,
                                                             uint32_t *pSurfaceFormatCount,
                                                             VkSurfaceFormatKHR_ *pSurfaceFormats);
VkResult_ wrap_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice_ gpu,
                                                                 VkSurfaceKHR_ surface,
                                                                 uint32_t *pPresentModeCount,
                                                                 uint32_t *pPresentModes);
VkResult_ wrap_vkCreateSwapchainKHR(VkDevice_ device,
                                            const VkSwapchainCreateInfoKHR_ *pCreateInfo,
                                            const void *pAllocator,
                                            VkSwapchainKHR_ *pSwapchain);
VkResult_ wrap_vkGetSwapchainImagesKHR(VkDevice_ device,
                                               VkSwapchainKHR_ swapchain,
                                               uint32_t *pSwapchainImageCount,
                                               VkImage_ *pSwapchainImages);
VkResult_ wrap_vkAcquireNextImageKHR(VkDevice_ device,
                                            VkSwapchainKHR_ swapchain,
                                            uint64_t timeout,
                                            VkSemaphore_ semaphore,
                                            VkFence_ fence,
                                            uint32_t *pImageIndex);
void wrap_vkGetDeviceQueue(VkDevice_ device,
                                  uint32_t queueFamilyIndex,
                                  uint32_t queueIndex,
                                  VkQueue_ *pQueue);

#endif /* sdlop_vk_offload_internal_h_ */
