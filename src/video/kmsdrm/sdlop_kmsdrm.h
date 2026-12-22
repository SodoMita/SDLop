/* SDLop - KMS/DRM video driver internals. Zlib license, see LICENSE. */

#ifndef sdlop_kmsdrm_h_
#define sdlop_kmsdrm_h_

#include "internal/sdlop_internal.h"
#include "sdlop_kmsdrm_dyn.h"

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include "../sdlop_egl_dyn.h"
#include <SDL3/SDL.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#include <sys/epoll.h>
#include <linux/netlink.h>
#include <linux/vt.h>
#include <linux/major.h>
#include <linux/kd.h>
#endif
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/ioctl.h>

#if !SDLOP_HAVE_EGL
typedef void *EGLSurface;
typedef void *EGLContext;
#ifndef EGL_NO_SURFACE
#define EGL_NO_SURFACE ((EGLSurface)0)
#endif
#endif

#ifndef EGL_PLATFORM_GBM_MESA
#define EGL_PLATFORM_GBM_MESA 0x31D7
#endif

#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#endif

#ifndef DRM_MODE_FB_MODIFIERS
#define DRM_MODE_FB_MODIFIERS	2
#endif

#ifndef DRM_MODE_PAGE_FLIP_ASYNC
#define DRM_MODE_PAGE_FLIP_ASYNC    2
#endif

#ifndef DRM_CAP_ASYNC_PAGE_FLIP
#define DRM_CAP_ASYNC_PAGE_FLIP 7
#endif

#ifndef DRM_CAP_CURSOR_WIDTH
#define DRM_CAP_CURSOR_WIDTH    8
#endif

#ifndef DRM_CAP_CURSOR_HEIGHT
#define DRM_CAP_CURSOR_HEIGHT   9
#endif

#ifndef DRM_CAP_PRIME
#define DRM_CAP_PRIME           0x0au
#endif

#ifndef DRM_PRIME_CAP_IMPORT
#define DRM_PRIME_CAP_IMPORT    0x1u
#endif

#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888 0x34325258u /* 'XR24' */
#endif

#ifndef DRM_FORMAT_ARGB8888
#define DRM_FORMAT_ARGB8888 0x34325241u /* 'AR24' */
#endif

typedef struct KMSDRM_DisplayData
{
    drmModeConnector *connector;    /* owned */
    drmModeCrtc *crtc;              /* owned */
    drmModeModeInfo mode;           /* mode selected for the window */
    drmModeModeInfo original_mode;  /* CRTC mode at init, restored on quit */
    uint32_t original_fb_id;        /* CRTC buffer at init (0 if none) */
    char name[32];                  /* e.g. "HDMI-A-1" */

    /* variable refresh rate (VRR): saved at init, re-applied on quit */
    bool saved_vrr;                 /* VRR state at init (restored on quit) */
    bool vrr_enabled;               /* we enabled it (log/restore bookkeeping) */
    int panel_orientation_degrees;  /* connector "panel orientation": 0/90/180/270 (SDLop has no display properties API; logged at init) */

    /* atomic modesetting state (available only after KMSDRM_AtomicTryInit) */
    struct KMSDRM_AtomicData {
        bool available;             /* client caps set + primary plane found + syms loaded */
        uint32_t primary_plane;     /* plane id of the CRTC's primary plane */
        uint32_t mode_blob;         /* drmModeCreatePropertyBlob for dd->mode (0 = none) */
        uint32_t plane_prop_fb_id;
        uint32_t plane_prop_crtc_id;
        uint32_t plane_prop_src_x, plane_prop_src_y, plane_prop_src_w, plane_prop_src_h;
        uint32_t plane_prop_crtc_x, plane_prop_crtc_y, plane_prop_crtc_w, plane_prop_crtc_h;
        uint32_t crtc_prop_active;
        uint32_t crtc_prop_mode_id;
        uint32_t conn_prop_crtc_id;
    } atomic;

    /* hardware cursor */
    struct gbm_bo *cursor_bo;
    /* cursor buffer when GBM is unavailable: a dumb buffer of our own, so a
       host without libgbm/Mesa still gets a hardware cursor */
    uint32_t cursor_dumb;
    uint32_t cursor_dumb_size;
    uint8_t *cursor_map;
    uint32_t *cursor_shadow;        /* premultiplied ARGB copy for software fallback */
    size_t cursor_shadow_size;
    uint64_t cursor_w, cursor_h;
    int32_t cursor_hot_x, cursor_hot_y;
    bool cursor_visible;
    bool default_cursor_shown;

    /* multi-display bookkeeping */
    SDL_DisplayID display_id;       /* core display (0 = none/retired) */
    bool connected;                 /* connector still present (hotplug) */
    int cursor_reference_count;     /* windows using this display's cursor */

    /* atomic cursor plane (env-gated: SDLOP_KMSDRM_ATOMIC_CURSOR=1).
     * Discovered once; 0 = unavailable. */
    struct KMSDRM_AtomicCursor {
        uint32_t plane_id;          /* 0 = not found */
        uint32_t fb_id;             /* FB built from cursor_bo (0 = none) */
        uint32_t prop_fb_id, prop_crtc_id;
        uint32_t prop_crtc_x, prop_crtc_y, prop_crtc_w, prop_crtc_h;
        uint32_t prop_src_x, prop_src_y, prop_src_w, prop_src_h;
    } atomic_cursor;
} KMSDRM_DisplayData;

typedef struct KMSDRM_WindowData KMSDRM_WindowData;

/* One in-flight page flip. The kernel keeps this pointer as the flip cookie,
 * so it must outlive the window if the wait times out: `abandoned` flips stay
 * on the device list until their event arrives, then their window resources
 * are released by kmsdrm_flip_reap(). */
typedef struct KMSDRM_Flip
{
    bool done;                      /* DRM flip event arrived */
    bool abandoned;                 /* window is gone; free resources on event */
    bool timed_out;                 /* a wait already logged the timeout */
    uint32_t crtc_id;
    KMSDRM_WindowData *window;      /* NULL only after the event was reaped */
    struct KMSDRM_Flip *next;
} KMSDRM_Flip;

struct KMSDRM_WindowData
{
    KMSDRM_DisplayData *display;

    /* ---- software (dumb buffer) scanout ---- */
    bool sw_active;                 /* dumb-buffer path in use */
    uint32_t sw_handle[2];
    uint32_t sw_fb_id[2];
    uint32_t sw_pitch;
    uint64_t sw_size;
    void *sw_map[2];                /* mmap'd dumb buffers */
    int sw_draw;                    /* index of the buffer the app draws into */
    int sw_front;                   /* index of the buffer programmed/flipped to the CRTC (-1: none yet) */
    bool sw_cursor_blended;         /* software cursor already drawn into sw_draw */

    /* ---- GL (GBM) scanout ---- */
    bool gl_active;
    bool gl_offload_active;         /* headless GPU GL offload active */
    bool gl_offload_prime;          /* offload uses PRIME linear BO scanout */
    void *gl_offload_surface;       /* SDLOP_GLOffloadSurface* */
    void *gl_offload_ctx;           /* SDLOP_GLOffloadContext* last bound */
    struct gbm_bo *prime_bo;        /* locked PRIME BO currently on CRTC */
    struct gbm_bo *prime_next_bo;   /* locked PRIME BO pending/next */
    struct gbm_surface *gs;
    struct gbm_bo *bo;              /* buffer currently on screen */
    struct gbm_bo *next_bo;         /* buffer pending front-buffer lock */
    EGLSurface egl_surface;
    bool egl_surface_dirty;         /* mode changed: recreate GBM/EGL surfaces on next swap */

    /* ---- shared ---- */
    uint32_t defer_events;          /* KMSDRM_DEFER_* bits, flushed one-shot from PumpEvents */
    KMSDRM_Flip *flip;              /* pageflip in flight, or NULL */
    bool crtc_programmed;           /* SetCrtc has been called at least once */
    bool lost_master;               /* last modeset/flip failed with EPERM/EACCES */
    Uint32 clear_color;
    float cursor_x, cursor_y;       /* last cursor position applied (window coords) */
    bool cursor_pos_valid;
};

typedef struct KMSDRM_FBInfo
{
    int drm_fd;
    uint32_t fb_id;
} KMSDRM_FBInfo;

typedef struct KMSDRM_DeviceData
{
    int devindex;
    int drm_fd;
    char devpath[32];

    KMSDRM_DisplayData displays[SDLOP_MAX_DISPLAYS];
    int num_displays;

    /* netlink socket for connector hotplug uevents (non-blocking, -1 = off) */
    int hotplug_fd;
    /* epoll fd exposing both the VT signal pipe and the DRM fd to SDL's
     * event wait, so flip completions wake SDL_WaitEventTimeout() immediately */
    int event_fd;

    struct gbm_device *gbm_dev;
    bool gbm_init;
    bool video_init;
    bool vt_active;                 /* false between VT_RELDISP and the acquire signal */
    bool vt_acquire_pending;        /* VT is ours but DRM master could not be taken yet */
    bool async_pageflip_support;
    bool no_flip;                   /* SDLOP_KMSDRM_NOFLIP=1: always modeset instead of page flip */
    KMSDRM_Flip *flips;             /* all page flips the kernel may still signal */
} KMSDRM_DeviceData;

typedef struct SDLOP_GLOffloadContext SDLOP_GLOffloadContext;

typedef struct kmsdrm_gl_context
{
    EGLContext ctx;
    uint32_t api; /* EGL_OPENGL_API or EGL_OPENGL_ES_API */
    bool is_offload;
    SDLOP_GLOffloadContext *offload_ctx;
} KMSDRMGLContext;

typedef struct KMSDRM_PrimeFBInfo
{
    int drm_fd;
    uint32_t fb_id;
    uint32_t gem_handle;
} KMSDRM_PrimeFBInfo;

bool kmsdrm_gl_is_permission_error(int err);
extern KMSDRM_DeviceData sdlop_kmsdrm;

void KMSDRM_XCursorQuit(void);
void kmsdrm_hide_cursor(KMSDRM_DisplayData *dd);
void kmsdrm_refresh_cursors(void);

/* DRM master helper shared by the GL path */
bool kmsdrm_ensure_master(KMSDRM_DeviceData *vid);

/* fb lifetime helper shared by the GL path */
KMSDRM_FBInfo *KMSDRM_FBFromBO(int drm_fd, struct gbm_bo *bo);
/* Queue a page flip for `windata` and install a per-flip cookie. Refuses with
 * EBUSY while the previous flip is still pending. `use_atomic` selects the
 * atomic plane update; `page_flip_flags` applies to the legacy ioctl. */
int KMSDRM_QueueFlip(KMSDRM_DeviceData *viddata, KMSDRM_WindowData *windata,
                     uint32_t fb_id, bool use_atomic, uint32_t page_flip_flags);
bool KMSDRM_WaitPageflip(KMSDRM_DeviceData *viddata, KMSDRM_WindowData *windata, int timeout_ms);
void KMSDRM_FlipHandler(int fd, unsigned int frame, unsigned int sec, unsigned int usec,
                        unsigned int crtc_id, void *data);
void KMSDRM_DestroySurfaces(KMSDRM_DeviceData *viddata, SDL_Window *window);
bool KMSDRM_RecreateScanout(SDLop_VideoDevice *device, SDL_Window *window, const drmModeModeInfo *mode);

KMSDRM_DeviceData *KMSDRM_GetDevice(void);
void KMSDRM_DestroySwScanout(SDL_Window *window);
bool KMSDRM_EnsureSwScanout(SDL_Window *window);
bool KMSDRM_PresentSw(KMSDRM_DeviceData *vid, SDL_Window *window);
/* Hotplug: re-scan connected connectors; add/remove core displays.
 * No-op unless hotplug_fd is open and a drm uevent arrived. */
void KMSDRM_HotplugCheck(KMSDRM_DeviceData *vid);
/* Atomic modesetting (sdlop_kmsdrm_atomic.c): enter on first present /
 * mode reprogram; page flip via drmModeAtomicCommit otherwise. Falls back
 * to the legacy drmModeSetCrtc/drmModePageFlip path internally on failure. */
void KMSDRM_AtomicTryInit(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd);
bool KMSDRM_AtomicModeset(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd, uint32_t fb_id);
int KMSDRM_AtomicFlip(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd, uint32_t fb_id,
                      void *flip_cookie);   /* 0 queued, -1 error (errno set) */
bool KMSDRM_AtomicEnabled(void);    /* env knob: SDLOP_KMSDRM_ATOMIC=0 disables */
/* Atomic cursor plane (sdlop_kmsdrm_atomic.c): true when
 * SDLOP_KMSDRM_ATOMIC_CURSOR=1 and the CRTC has a usable cursor plane. */
bool KMSDRM_AtomicCursorAvailable(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd);
bool KMSDRM_AtomicCursorShow(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd,
                             int32_t x, int32_t y);
bool KMSDRM_AtomicCursorHide(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd);
void KMSDRM_LogPlanes(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd);
/* Union of fourccs advertised by every plane on the device (all CRTCs);
 * used to pick a GL scanout format the KMS planes actually accept
 * (virtio-gpu 2D's primary plane is XR24-only). Returns false when the
 * plane API is unavailable. */
bool KMSDRM_PlaneFormatsUnion(int fd, uint32_t *xrgb8888, uint32_t *argb8888);
/* Full union of plane fourccs as a deduplicated list (same semantics). */
bool KMSDRM_PlaneFormatsUnionList(int fd, uint32_t *out, size_t capacity, size_t *num_out);
/* Deferred (one-shot, coalesced) window notifications: driver code arms
 * bits instead of sending events synchronously; kmsdrm_PumpEvents flushes
 * them once per pump (swa pml_defer port). Window dims are read at flush
 * time. */
#define KMSDRM_DEFER_SIZE 0x1u /* send RESIZED + PIXEL_SIZE_CHANGED */
#define KMSDRM_DEFER_DRAW 0x2u /* send EXPOSED (app repaint request) */
void KMSDRM_DeferEvent(SDL_Window *window, uint32_t bits);
void KMSDRM_FlushDeferred(void);

void KMSDRM_DestroyGLSurfaces(KMSDRM_WindowData *windata);
void KMSDRM_GL_Deinit(void);

/* GL (EGL/GBM) thunks - sdlop_kmsdrm_gl.c */
void *KMSDRM_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window);
bool KMSDRM_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context);
bool KMSDRM_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window);
void KMSDRM_GL_DeleteContext(SDLop_VideoDevice *device, void *context);
SDL_FunctionPointer KMSDRM_GL_GetProcAddress(SDLop_VideoDevice *device, const char *proc);
bool KMSDRM_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval);
bool KMSDRM_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval);
void *KMSDRM_EGL_GetDisplay(SDLop_VideoDevice *device);
void *KMSDRM_EGL_GetConfig(SDLop_VideoDevice *device);
void *KMSDRM_EGL_GetWindowSurface(SDLop_VideoDevice *device, SDL_Window *window);

/* Vulkan WSI (VK_KHR_surface + VK_KHR_display) - sdlop_kmsdrm_vulkan.c */
bool SDLOP_KMSDRM_Vulkan_CreateSurface(SDLop_VideoDevice *device, SDL_Window *window,
                                       void *instance, const void *allocator, Uint64 *surface);
const char *const *SDLOP_KMSDRM_Vulkan_GetInstanceExtensions(SDLop_VideoDevice *device, Uint32 *count);

/* shared bits for the Vulkan module (sdlop_kmsdrm_vulkan.c) */
int KMSDRM_ModeRefreshMHz(const drmModeModeInfo *m);

void kmsdrm_PumpEvents(SDLop_VideoDevice *device, int timeout_ms);
int kmsdrm_GetEventFD(SDLop_VideoDevice *device);
void kmsdrm_event_wake_init(KMSDRM_DeviceData *vid);
void kmsdrm_event_wake_quit(KMSDRM_DeviceData *vid);

/* Shared between the split driver TUs. */
bool KMSDRM_CrtcGetVrr(int fd, uint32_t crtc_id);
bool kmsdrm_is_permission_error(int err);
bool kmsdrm_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
bool kmsdrm_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window);
bool kmsdrm_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
bool kmsdrm_connector_check_vrr_capable(int fd, uint32_t connector_id, const char *name);
bool kmsdrm_create_dumb(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata, uint32_t w, uint32_t h);
bool kmsdrm_ensure_cursor_bo(KMSDRM_DisplayData *dd);
bool kmsdrm_init_displays(void);
bool kmsdrm_present_sw(KMSDRM_DeviceData *vid, SDL_Window *window);
drmModeModeInfo kmsdrm_select_mode_for_window(SDL_Window *window, KMSDRM_DisplayData *dd, bool fullscreen);
int KMSDRM_ConnectorGetOrientation(int fd, uint32_t connector_id);
int kmsdrm_flip_timeout_ms(void);
void KMSDRM_CrtcSetVrr(int fd, uint32_t crtc_id, bool enabled);
void kmsdrm_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
void kmsdrm_blend_sw_cursor(KMSDRM_WindowData *windata);
void kmsdrm_cursor_dumb_free(KMSDRM_DisplayData *dd);
void kmsdrm_cursor_state_reset(void);
void kmsdrm_deinit_displays(void);
void kmsdrm_destroy_dumb(KMSDRM_DeviceData *vid, KMSDRM_WindowData *windata);
void kmsdrm_fill_sw(KMSDRM_WindowData *windata, uint32_t w, uint32_t h, uint32_t argb);
void kmsdrm_flip_drain(KMSDRM_DeviceData *vid);
void kmsdrm_flip_reap(KMSDRM_DeviceData *vid);
void kmsdrm_log(const char *fmt, ...);
void kmsdrm_move_cursor(KMSDRM_DisplayData *dd, float x, float y);
void kmsdrm_restore_original_mode(KMSDRM_DeviceData *vid, KMSDRM_DisplayData *dd);
void kmsdrm_show_cursor(KMSDRM_DisplayData *dd);

/* Shared between the split driver TUs. */
bool kmsdrm_Init(SDLop_VideoDevice *device);
bool kmsdrm_vt_init(void);
extern int kmsdrm_vt_pipe[2];
extern bool kmsdrm_vt_refused;
extern int kmsdrm_vt_console_fd;
extern int kmsdrm_vt_num;
int kmsdrm_vt_active_number(int fd);
void kmsdrm_vt_check(void);
void kmsdrm_vt_finish_acquire(KMSDRM_DeviceData *vid);
void kmsdrm_vt_shutdown(void);

/* Shared between the split driver TUs. */
KMSDRM_DeviceData *kmsdrm_vid(void);
KMSDRM_PrimeFBInfo *kmsdrm_prime_fb_from_bo(int drm_fd, struct gbm_bo *bo);
bool kmsdrm_ensure_egl_display(void);
bool kmsdrm_can_try_prime(KMSDRM_DeviceData *dev);
bool kmsdrm_double_buffer(void);
bool kmsdrm_gl_create_surfaces(SDLop_VideoDevice *device, SDL_Window *window);
extern bool kmsdrm_offload_decided;
extern bool kmsdrm_prime_disabled;
extern bool kmsdrm_use_offload;
extern int kmsdrm_swap_interval;
void kmsdrm_release_prime_bos(KMSDRM_WindowData *windata);

#endif /* sdlop_kmsdrm_h_ */
