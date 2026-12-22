/* SDLop - GL offload internals shared by sdlop_gl_offload*.c (GL/EGL constants, offload state, context/surface layouts). Zlib license, see LICENSE. */

#ifndef sdlop_gl_offload_internal_h_
#define sdlop_gl_offload_internal_h_

#include "sdlop_gl_offload.h"
#include "sdlop_egl_dyn.h"

#ifdef SDLop_VIDEO_KMSDRM
#include <gbm.h>
#endif

#ifndef EGL_PLATFORM_DEVICE_EXT
#define EGL_PLATFORM_DEVICE_EXT 0x313F
#endif
#ifndef EGL_PLATFORM_GBM_MESA
#define EGL_PLATFORM_GBM_MESA 0x31D7
#endif
#ifndef EGL_DRM_DEVICE_FILE_EXT
#define EGL_DRM_DEVICE_FILE_EXT 0x3233
#endif
#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif
#ifndef EGL_OPENGL_ES3_BIT
#define EGL_OPENGL_ES3_BIT 0x0040
#endif
#ifndef EGL_CONTEXT_MAJOR_VERSION_KHR
#define EGL_CONTEXT_MAJOR_VERSION_KHR 0x3098
#endif
#ifndef EGL_CONTEXT_MINOR_VERSION_KHR
#define EGL_CONTEXT_MINOR_VERSION_KHR 0x30FB
#endif
#ifndef EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR
#define EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR 0x30FD
#endif
#ifndef EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR
#define EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR 0x00000001
#endif
#ifndef EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR
#define EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR 0x00000002
#endif
#ifndef EGL_CONTEXT_FLAGS_KHR
#define EGL_CONTEXT_FLAGS_KHR 0x30FC
#endif
#ifndef EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR
#define EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR 0x00000001
#endif
#ifndef EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR
#define EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR 0x00000002
#endif
#ifndef EGL_SWAP_BEHAVIOR
#define EGL_SWAP_BEHAVIOR 0x3093
#endif
#ifndef EGL_BUFFER_PRESERVED
#define EGL_BUFFER_PRESERVED 0x3094
#endif
#ifndef EGL_OPENGL_API
#define EGL_OPENGL_API 0x30A2
#endif
#ifndef EGL_CONTEXT_CLIENT_VERSION
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#endif

#ifndef GBM_FORMAT_XRGB8888
#define GBM_FORMAT_XRGB8888 0x34325258u
#endif
#ifndef GBM_FORMAT_ARGB8888
#define GBM_FORMAT_ARGB8888 0x34325241u
#endif
#ifndef GBM_BO_USE_SCANOUT
#define GBM_BO_USE_SCANOUT (1u << 0)
#endif
#ifndef GBM_BO_USE_RENDERING
#define GBM_BO_USE_RENDERING (1u << 2)
#endif
#ifndef GBM_BO_USE_LINEAR
#define GBM_BO_USE_LINEAR (1u << 4)
#endif

/* Minimal GL constants (avoid requiring <GL/gl.h> or <GLES2/gl2.h>) */
#define GL_NO_ERROR_                   0x0000u
#define GL_INVALID_ENUM_               0x0500u
#define GL_PACK_ROW_LENGTH_            0x0D02u
#define GL_PACK_ALIGNMENT_             0x0D05u
#define GL_RGBA_                       0x1908u
#define GL_RGB_                        0x1907u
#define GL_UNSIGNED_BYTE_              0x1401u
#define GL_RENDERER_                   0x1F01u
#define GL_BGRA_                       0x80E1u
#define GL_IMPLEMENTATION_COLOR_READ_FORMAT_ 0x8B9Bu
#define GL_FRAMEBUFFER_BINDING_        0x8CA6u
#define GL_READ_FRAMEBUFFER_           0x8CA8u
#define GL_READ_FRAMEBUFFER_BINDING_   0x8CAAu
#define GL_FRAMEBUFFER_                0x8D40u

#if SDLOP_HAVE_EGL
typedef void *SDLOP_EGLDeviceEXT;
typedef EGLBoolean (*SDLOP_PFN_eglQueryDevicesEXT)(EGLint max_devices, SDLOP_EGLDeviceEXT *devices, EGLint *num_devices);
typedef const char *(*SDLOP_PFN_eglQueryDeviceStringEXT)(SDLOP_EGLDeviceEXT device, EGLint name);
typedef EGLDisplay (*SDLOP_PFN_eglGetPlatformDisplayEXT)(EGLenum platform, void *native_display, const EGLint *attrib_list);

typedef const unsigned char *(*SDLOP_PFN_glGetString)(unsigned int name);
typedef unsigned int (*SDLOP_PFN_glGetError)(void);
typedef void (*SDLOP_PFN_glGetIntegerv)(unsigned int pname, int *data);
typedef void (*SDLOP_PFN_glPixelStorei)(unsigned int pname, int param);
typedef void (*SDLOP_PFN_glBindFramebuffer)(unsigned int target, unsigned int framebuffer);
typedef void (*SDLOP_PFN_glReadPixels)(int x, int y, int width, int height,
                                       unsigned int format, unsigned int type, void *pixels);
typedef void (*SDLOP_PFN_glFinish)(void);

struct SDLOP_GLOffloadContext
{
    EGLContext egl_ctx;
    uint32_t api; /* EGL_OPENGL_API or EGL_OPENGL_ES_API */
};

struct SDLOP_GLOffloadSurface
{
    EGLSurface egl_surface;
    int w;
    int h;
    bool is_pbuffer;
    bool is_prime;
#ifdef SDLop_VIDEO_KMSDRM
    struct gbm_surface *gbm_surf;
#endif
};

typedef struct SDLOP_GLOffloadState
{
    bool probed;
    bool available;
    bool prefer_gbm;
    bool egl_ref_held;
    bool is_pbuffer;
    EGLDisplay dpy;
    uint32_t gbm_visual_id;
    int render_fd;
#ifdef SDLop_VIDEO_KMSDRM
    struct gbm_device *gbm_dev;
    bool gbm_ref_held;
#endif
    char desc[256];

    /* GL proc cache for readback */
    void *gl_fallback_lib;
    bool gl_fallback_tried;
    bool read_format_checked;
    unsigned int read_format;

    /* Reusable CPU readback staging buffer */
    uint8_t *staging;
    size_t staging_cap;
} SDLOP_GLOffloadState;

typedef struct SavedEGLState
{
    EGLDisplay dpy;
    EGLContext ctx;
    EGLSurface draw;
    EGLSurface read;
    EGLenum api;
} SavedEGLState;

bool SDLOP_pick_offload_config(EGLDisplay dpy, uint32_t api, bool is_pbuffer,
                               uint32_t visual_id, int r, int g, int b, int a,
                               int depth, int stencil, int samples, EGLConfig *out);
void SDLOP_save_egl_state(SavedEGLState *s);
void SDLOP_restore_egl_state(const SavedEGLState *s);
extern SDLOP_GLOffloadState sdlop_gl_offload;
SDL_FunctionPointer SDLOP_lookup_gl_proc(const char *proc);
#endif /* SDLOP_HAVE_EGL */

#endif /* sdlop_gl_offload_internal_h_ */
