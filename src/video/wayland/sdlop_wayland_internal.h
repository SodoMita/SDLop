/* SDLop - Wayland driver internals shared between sdlop_wayland.c, sdlop_wayland_gl.c and sdlop_wayland_vulkan.c. Zlib license, see LICENSE. */

#ifndef sdlop_wayland_internal_h_
#define sdlop_wayland_internal_h_

#include "internal/sdlop_internal.h"
#include <stdbool.h>
#if defined(__linux__)
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include <sys/mman.h>
#include <limits.h>
#include <string.h>
#include <linux/input-event-codes.h>
#endif

/* Wayland's protocol defines wl_pointer.button codes as Linux
 * input-event-codes regardless of OS (matching SDL3's SDL_waylandevents.c). */
#ifndef BTN_LEFT
#define BTN_LEFT    0x110
#define BTN_RIGHT   0x111
#define BTN_MIDDLE  0x112
#define BTN_SIDE    0x113
#define BTN_EXTRA   0x114
#define BTN_FORWARD 0x115
#define BTN_BACK    0x116
#endif

struct wl_display;
struct wl_surface;

/* one wl_shm buffer of a window's software-presentation cycle */
#define SDLOP_WL_SHM_MAX_BUFFERS 3
typedef struct WaylandShmBuffer
{
    struct wl_buffer *buffer;   /* at the cycle's current size; NULL until needed */
    struct wl_buffer *retired;  /* an older size the compositor still holds */
    struct wl_shm_pool *pool;   /* the memory, kept across sizes */
    void *map;
    size_t size;                /* capacity of map / pool */
    bool busy;      /* committed, wl_buffer.release not yet received */
    SDL_Rect stale; /* shadow region not yet copied into this buffer (w == 0: none) */
} WaylandShmBuffer;

typedef struct WaylandWindowData
{
    SDL_Window *window;
    struct wl_surface *surface;
    struct xdg_surface *xsurface;
    struct xdg_toplevel *toplevel;
    struct xdg_popup *popup;      /* SDL_WINDOW_TOOLTIP / SDL_WINDOW_POPUP_MENU */

    /* software presentation (see "shm buffers" below) */
    WaylandShmBuffer shm[SDLOP_WL_SHM_MAX_BUFFERS];
    int num_shm;
    int buffer_w, buffer_h;         /* size of the shm[] buffers */
    WaylandShmBuffer *front;        /* last committed shm[] buffer; NULL: clear colour or nothing */
    WaylandShmBuffer *offload_buf;  /* acquired by the GL offload, committed by PresentOffloadShm */
    void *shadow;                   /* window surface pixels (stable between presents) */
    int shadow_w, shadow_h;
    struct wl_buffer *clear_buffer; /* 1x1 clear colour, scaled by the viewport */
    uint32_t clear_buffer_color;
    struct wp_viewport *viewport;
    int dest_w, dest_h;             /* last requested viewport destination (-1: none) */

    /* HiDPI (stock scale_factor model): the preferred scale of the surface
     * comes from wp_fractional_scale_v1, else wl_surface v6
     * preferred_buffer_scale, else the largest scale of the entered outputs.
     * SDL_WINDOW_HIGH_PIXEL_DENSITY windows render round(size * scale)
     * pixels, shown at the logical size by the viewport (or an integer
     * buffer scale without wp_viewporter, the scale then rounded up). */
    struct wp_fractional_scale_v1 *fractional;
    double scale_factor;
    bool buffer_scale_received;
    struct wl_output *entered[8];
    int num_entered;
    int pixel_w, pixel_h; /* pixel size last reported (PIXEL_SIZE_CHANGED) */

    bool configured;
    bool mapped;
    bool moved_reported; /* stock emits exactly one MOVED(0,0) per window */
    struct wl_output *output; /* output the surface currently intersects */
    uint32_t toplevel_states;
    int pending_w, pending_h;

    /* interactive resizes (stock): while the compositor reports the
     * resizing state, a configure is applied (and acked) only once the
     * frame callback of the last commit has fired - the newest one wins,
     * so the client applies at most one size per presented frame */
    bool resizing;
    bool ack_pending;           /* a configure waits for the frame callback */
    uint32_t ack_serial;
    Uint64 ack_pending_since;   /* SDL_GetTicks(): safety valve */
    struct wl_callback *frame_cb;
    bool frame_inflight;        /* frame_cb went out with a commit */

    /* SDL 3.4 window management */
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct zwp_idle_inhibitor_v1 *idle_inhibitor;
    struct zwp_keyboard_shortcuts_inhibitor_v1 *shortcuts_inhibitor;
    struct xdg_dialog_v1 *dialog;      /* SDL_WINDOW_MODAL (xdg_wm_dialog_v1) */
    int hit_test_result;               /* SDL_HitTestResult under the pointer */
    struct wp_alpha_modifier_surface_v1 *alpha; /* SDL_SetWindowOpacity, created on first use */
    bool transparent;    /* SDL_WINDOW_TRANSPARENT: ARGB8888 buffers, no opaque region */
    bool clear_explicit; /* SDLop_SetWindowClearColor called: an opaque clear even when transparent */
    struct xdg_toplevel_icon_v1 *icon; /* SDL_SetWindowIcon, kept for re-shown toplevels */
    struct zxdg_exported_v2 *exported; /* xdg-foreign handle of the toplevel (portal dialog parent) */
    struct wl_buffer **icon_buffers;   /* must outlive the icon */
    int num_icon_buffers;

    /* GL presentation state (managed by sdlop_wayland_gl.c) */
    void *gl_surface; /* EGLSurface or SDLOP_GLOffloadSurface* */
    void *gl_egl_window; /* wl_egl_window backing the EGLSurface */
    void *gl_offload_ctx; /* SDLOP_GLOffloadContext* last bound */
    bool gl_active;
    bool gl_offload_active;
} WaylandWindowData;

typedef struct WaylandDeviceData
{
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    SDL_KeyboardID keyboard_id;
    SDL_MouseID pointer_id;
    struct wl_keyboard *keyboard;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
#define SDLOP_MAX_OUTPUTS 16
    struct
    {
        struct wl_output *output;
        uint32_t name; /* registry name, for global_remove */
        int32_t scale;
        int32_t x, y;             /* geometry (logical origin) */
        int32_t mode_w, mode_h;   /* current mode, pixels */
        char name_str[64];        /* xdg output name, when known */
        SDL_DisplayID display_id; /* core display, once registered */
    } outputs[SDLOP_MAX_OUTPUTS];
    int num_outputs;
    struct
    {
        bool active;
        Uint64 id;
        float nx, ny; /* last normalized position, for dx/dy */
    } fingers[16];
    struct xdg_wm_base *wm_base;
    uint32_t compositor_version;
    uint32_t seat_version;
    bool has_dmabuf;
    bool has_wl_drm;

    SDL_Window *pointer_focus;
    SDL_Window *touch_focus;
    /* wheel, per pointer frame (stock SDL3's model): a frame's value120
     * (seat v8+) or discrete (v5-7) steps win over its continuous value,
     * which counts 10 units per detent */
    float axis_x_acc, axis_y_acc;
    Uint8 axis_x_type, axis_y_type; /* AXIS_CONTINUOUS / AXIS_DISCRETE / AXIS_VALUE120 */
    SDL_MouseWheelDirection axis_direction;

    /* relative mouse mode (pointer lock) */
    struct zwp_pointer_constraints_v1 *pointer_constraints;
    struct zwp_relative_pointer_manager_v1 *relative_manager;
    struct wp_cursor_shape_manager_v1 *cursor_shape_manager;
    struct xdg_toplevel_icon_manager_v1 *toplevel_icon_manager;
    struct zxdg_exporter_v2 *exporter; /* xdg-foreign: toplevel handles for other clients */
    struct xdg_wm_dialog_v1 *wm_dialog;
    struct wp_alpha_modifier_v1 *alpha_modifier;
    struct wp_pointer_warp_v1 *pointer_warp;
    /* touchpad pinch (stock: zwp_pointer_gestures_v1 up to v3) */
    struct zwp_pointer_gestures_v1 *pointer_gestures;
    struct zwp_pointer_gesture_pinch_v1 *gesture_pinch; /* of `pointer` */
    SDL_Window *pinch_focus;
    struct wp_cursor_shape_device_v1 *cursor_shape_device; /* of `pointer` */
    struct zwp_locked_pointer_v1 *locked_pointer;
    struct zwp_relative_pointer_v1 *relative_pointer;
    SDL_Window *relative_lock_window;
    float rel_x_acc, rel_y_acc;

    /* SDL 3.4 window management / cursors */
    struct zxdg_decoration_manager_v1 *decoration_manager;
    struct zwp_idle_inhibit_manager_v1 *idle_inhibit_manager;
    struct zwp_keyboard_shortcuts_inhibit_manager_v1 *shortcuts_inhibit_manager;
    struct xdg_activation_v1 *activation;
    struct wp_viewporter *viewporter;
    struct wp_fractional_scale_manager_v1 *fractional_manager;
    struct wl_event_queue *shm_queue; /* wl_buffer.release of window buffers only */
    struct zwp_confined_pointer_v1 *confined_pointer;
    SDL_Window *confine_window;
    uint32_t pointer_serial;      /* last wl_pointer.enter serial (set_cursor) */
    uint32_t input_serial;        /* last button/key serial (xdg_popup grab) */
    uint32_t keyboard_serial;     /* last wl_keyboard.enter serial */
    struct sdlop_xcursor_theme *cursor_theme;
    bool cursor_theme_tried;
} WaylandDeviceData;

extern WaylandDeviceData wayland_data;

/* forward decls (pointer lock helpers, defined below) */
bool wayland_arm_pointer_lock(SDL_Window *window);
void wayland_release_pointer_lock(void);

/* main wayland module (sdlop_wayland.c) */
struct wl_display *SDLOP_Wayland_GetDisplay(void);
uint32_t SDLOP_Wayland_GetSelectionSerial(void);
struct wl_surface *SDLOP_Wayland_GetWindowSurfaceHandle(SDL_Window *window);
/* size of the window's buffers: round(size * scale) for
 * SDL_WINDOW_HIGH_PIXEL_DENSITY windows, else the window size */
void SDLOP_Wayland_GetWindowPixelSize(SDL_Window *window, int *pw, int *ph);

/* per-window presentation state (WaylandWindowData fields, exposed so the
 * GL module can take over buffer management without EGL types here) */
void SDLOP_Wayland_SetGLActive(SDL_Window *window, bool active);
bool SDLOP_Wayland_IsGLActive(SDL_Window *window);
void SDLOP_Wayland_SetGLOffloadActive(SDL_Window *window, bool active);
bool SDLOP_Wayland_IsGLOffloadActive(SDL_Window *window);
void *SDLOP_Wayland_GetGLSurfaceSlot(SDL_Window *window); /* -> EGLSurface or SDLOP_GLOffloadSurface* storage */
void *SDLOP_Wayland_GetGLEGLWindowSlot(SDL_Window *window); /* -> wl_egl_window storage */
void *SDLOP_Wayland_GetGLOffloadContextSlot(SDL_Window *window); /* -> SDLOP_GLOffloadContext* storage */
bool SDLOP_Wayland_CompositorHasHardwareBuffers(void);
bool SDLOP_Wayland_AcquireOffloadShm(SDL_Window *window, void **pixels_out, int *pitch_out, int *w_out, int *h_out);
bool SDLOP_Wayland_PresentOffloadShm(SDL_Window *window);

/* GL module (sdlop_wayland_gl.c) - vtable entry points */
void *SDLOP_Wayland_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window);
bool SDLOP_Wayland_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context);
bool SDLOP_Wayland_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_Wayland_GL_DeleteContext(SDLop_VideoDevice *device, void *context);
SDL_FunctionPointer SDLOP_Wayland_GL_GetProcAddressThunk(SDLop_VideoDevice *device, const char *proc);
bool SDLOP_Wayland_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval);
bool SDLOP_Wayland_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval);
void SDLOP_Wayland_GL_WindowDestroyed(SDL_Window *window);
void *SDLOP_Wayland_EGL_GetDisplay(SDLop_VideoDevice *device);
void *SDLOP_Wayland_EGL_GetConfig(SDLop_VideoDevice *device);
void *SDLOP_Wayland_EGL_GetWindowSurface(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_Wayland_GL_WindowResized(SDL_Window *window);
void SDLOP_Wayland_GL_Deinit(void);

/* Vulkan module (sdlop_wayland_vulkan.c) - vtable entry point */
bool SDLOP_Wayland_Vulkan_CreateSurface(SDLop_VideoDevice *device, SDL_Window *window, void *instance, const void *allocator, Uint64 *surface);
bool SDLOP_Wayland_Vulkan_GetPresentationSupport(SDLop_VideoDevice *device, void *instance, void *physical_device, Uint32 queue_family);

/* clipboard module (sdlop_wayland_clipboard.c) */
struct wl_registry;
struct wl_seat;
bool SDLOP_Wayland_Clipboard_Global(struct wl_registry *registry, uint32_t name, const char *interface,
                                    uint32_t version); /* true = bound */
void SDLOP_Wayland_Clipboard_SeatAdded(struct wl_seat *seat);
void SDLOP_Wayland_Clipboard_Quit(void);
bool SDLOP_Wayland_Clipboard_Available(void);
bool SDLOP_Wayland_PrimarySelection_Available(void);
bool SDLOP_Wayland_SetClipboardData(SDLop_VideoDevice *device);
void *SDLOP_Wayland_GetClipboardData(SDLop_VideoDevice *device, const char *mime_type, size_t *size);
bool SDLOP_Wayland_HasClipboardData(SDLop_VideoDevice *device, const char *mime_type);
const char *const *SDLOP_Wayland_GetTextMimeTypes(SDLop_VideoDevice *device, size_t *num_mime_types);
bool SDLOP_Wayland_SetPrimarySelectionText(SDLop_VideoDevice *device, const char *text);
char *SDLOP_Wayland_GetPrimarySelectionText(SDLop_VideoDevice *device);
bool SDLOP_Wayland_HasPrimarySelectionText(SDLop_VideoDevice *device);

/* text input module (sdlop_wayland_textinput.c) */
bool SDLOP_Wayland_TextInput_Global(struct wl_registry *registry, uint32_t name, const char *interface,
                                    uint32_t version); /* true = bound */
void SDLOP_Wayland_TextInput_SeatAdded(struct wl_seat *seat);
bool SDLOP_Wayland_TextInput_Available(void);
void SDLOP_Wayland_TextInput_Update(void); /* keyboard focus changed */
bool SDLOP_Wayland_TextInput_Start(SDL_Window *window);
bool SDLOP_Wayland_TextInput_Stop(SDL_Window *window);
bool SDLOP_Wayland_TextInput_UpdateArea(SDL_Window *window);
bool SDLOP_Wayland_TextInput_ClearComposition(SDL_Window *window);
void SDLOP_Wayland_TextInput_WindowDestroyed(SDL_Window *window);
void SDLOP_Wayland_TextInput_Quit(void);

/* tablet module (sdlop_wayland_tablet.c) */
bool SDLOP_Wayland_Tablet_Global(struct wl_registry *registry, uint32_t name, const char *interface,
                                 uint32_t version); /* true = handled */
void SDLOP_Wayland_Tablet_SeatAdded(struct wl_seat *seat);
void SDLOP_Wayland_Tablet_WindowDestroyed(SDL_Window *window);
void SDLOP_Wayland_Tablet_Quit(void);
SDL_Window *SDLOP_Wayland_WindowFromSurface(struct wl_surface *surface);
struct wp_cursor_shape_manager_v1 *SDLOP_Wayland_GetCursorShapeManager(void);

typedef struct WaylandCursor
{
    struct wl_buffer *buffer;
    int w, h, hot_x, hot_y;
    uint32_t shape; /* wp_cursor_shape_device_v1 shape of a system cursor, 0 = none */
} WaylandCursor;

extern const struct xdg_surface_listener wayland_xsurface_listener;
extern const struct xdg_toplevel_listener wayland_toplevel_listener;
void wayland_window_cancel_frame(WaylandWindowData *wd);

/* Shared between the split driver TUs. */
float wayland_output_scale(struct wl_output *output);
extern WaylandCursor *wayland_hit_test_cursors[SDL_HITTEST_RESIZE_LEFT + 1];
SDL_Window *wayland_window_from_surface(struct wl_surface *surface);
bool wayland_pointer_has_frames(const WaylandDeviceData *d);
bool wayland_ClearComposition(SDLop_VideoDevice *device, SDL_Window *window);
bool wayland_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
bool wayland_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
bool wayland_StartTextInput(SDLop_VideoDevice *device, SDL_Window *window, SDL_PropertiesID props);
bool wayland_StopTextInput(SDLop_VideoDevice *device, SDL_Window *window);
bool wayland_UpdateTextInputArea(SDLop_VideoDevice *device, SDL_Window *window);
bool wayland_rgb_pitch(int w, int *pitch);
extern const struct wl_keyboard_listener wayland_keyboard_listener;
extern const struct wl_output_listener wayland_output_listener;
extern const struct wl_pointer_listener wayland_pointer_listener;
extern const struct wl_registry_listener wayland_registry_listener;
extern const struct wl_surface_listener wayland_surface_listener;
extern const struct wl_touch_listener wayland_touch_listener;
extern const struct wp_fractional_scale_v1_listener wayland_fractional_listener;
extern const struct xdg_wm_base_listener wayland_wm_base_listener;
struct wl_buffer *wayland_create_shm_argb_buffer(const uint32_t *argb, int w, int h, int pitch_px, int bw, int bh, int ox, int oy);
void wayland_apply_cursor(uint32_t serial);
void wayland_destroy_pinch_gesture(void);
void wayland_ensure_pinch_gesture(void);
void wayland_flush_pointer_frame(WaylandDeviceData *d);
void wayland_free_cursor_data(WaylandCursor *wc);
void wayland_update_hit_test(SDL_Window *window, float x, float y);
void wayland_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
void wayland_GetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h);
void wayland_cursor_quit(void);
void wayland_window_forget_output(SDL_Window *window, struct wl_output *output);
void wayland_window_set_scale_factor(SDL_Window *window, double factor);
void wayland_window_update_output_scale(SDL_Window *window);

/* Shared between the split driver TUs. */
bool wayland_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window);
bool wayland_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface);
bool wayland_Init(SDLop_VideoDevice *device);
bool wayland_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window);
bool wayland_SetWindowModal(SDLop_VideoDevice *device, SDL_Window *window, bool modal);
bool wayland_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window);
bool wayland_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window);
bool wayland_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window);
bool wayland_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects);
void wayland_apply_size_limits(SDL_Window *window);
void wayland_request_activation(SDL_Window *window);
void wayland_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_HideWindow(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_Quit(SDLop_VideoDevice *device);
void wayland_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window);
void wayland_window_check_resize_stall(SDL_Window *window);

/* Shared between the split driver TUs. */
WaylandShmBuffer *wayland_shm_acquire(WaylandWindowData *wd);
bool wayland_ResizeWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *surface);
bool wayland_window_resize_buffers(SDL_Window *window, int w, int h);
uint32_t wayland_window_clear_xrgb(SDL_Window *window);
void wayland_fill_xrgb(void *pixels, size_t npix, uint32_t color);
void wayland_shm_commit(WaylandWindowData *wd, WaylandShmBuffer *b, const SDL_Rect *rects, int numrects);
void wayland_shm_set_size(WaylandWindowData *wd, int w, int h);
void wayland_surface_set_buffer_geometry(SDL_Window *window, WaylandWindowData *wd, int bw, int bh);
void wayland_window_commit(SDL_Window *window);
void wayland_window_destroy_buffers(WaylandWindowData *wd);
void wayland_window_update_opaque_region(SDL_Window *window, WaylandWindowData *wd);
void wayland_window_update_pixel_size(SDL_Window *window, bool force_resize);

#endif /* sdlop_wayland_internal_h_ */
