/* SDLop - X11 driver internals shared by the window, GL and Vulkan modules. Zlib license, see LICENSE. */

#ifndef sdlop_x11_internal_h_
#define sdlop_x11_internal_h_

#include "internal/sdlop_internal.h"
#include "sdlop_x11_dyn.h"
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <poll.h>
#include <math.h>
#include <dlfcn.h>

/* ------------------------------------------------------------------ */
/* protocol constants not exported by the core xcb headers             */
/* ------------------------------------------------------------------ */

/* ICCCM WM_SIZE_HINTS flags */
#define X11_HINT_US_POSITION  (1u << 0)
#define X11_HINT_P_POSITION   (1u << 2)
#define X11_HINT_P_SIZE       (1u << 3)
#define X11_HINT_P_MIN_SIZE   (1u << 4)
#define X11_HINT_P_MAX_SIZE   (1u << 5)
#define X11_HINT_P_ASPECT     (1u << 7)
#define X11_HINT_P_WIN_GRAVITY (1u << 9)

/* ICCCM WM_HINTS flags / states */
#define X11_WMHINT_INPUT 1u
#define X11_WMHINT_STATE 2u
#define X11_WMHINT_URGENCY (1u << 8)
#define X11_STATE_WITHDRAWN 0
#define X11_STATE_NORMAL 1
#define X11_STATE_ICONIC 3

/* EWMH _NET_WM_STATE actions */
#define NET_WM_STATE_REMOVE 0
#define NET_WM_STATE_ADD 1

/* XInput2 */
#define X11_XI_ALL_MASTER_DEVICES 1

/* xcb_send_event always transmits 32 bytes */
typedef union X11Event32
{
    char bytes[32];
    xcb_client_message_event_t client;
    xcb_unmap_notify_event_t unmap;
} X11Event32;

/* ------------------------------------------------------------------ */
/* atoms                                                               */
/* ------------------------------------------------------------------ */

#define X11_ATOM_LIST(X)                  \
    X(WM_PROTOCOLS)                       \
    X(WM_DELETE_WINDOW)                   \
    X(WM_CHANGE_STATE)                    \
    X(WM_STATE)                           \
    X(WM_CLIENT_MACHINE)                  \
    X(UTF8_STRING)                        \
    X(_NET_WM_PING)                       \
    X(_NET_WM_PID)                        \
    X(_NET_WM_NAME)                       \
    X(_NET_WM_ICON_NAME)                  \
    X(_NET_WM_STATE)                      \
    X(_NET_WM_STATE_FULLSCREEN)           \
    X(_NET_WM_STATE_MAXIMIZED_VERT)       \
    X(_NET_WM_STATE_MAXIMIZED_HORZ)       \
    X(_NET_WM_STATE_HIDDEN)               \
    X(_NET_WM_STATE_FOCUSED)              \
    X(_NET_WM_STATE_ABOVE)                \
    X(_NET_WM_STATE_SKIP_TASKBAR)         \
    X(_NET_WM_STATE_SKIP_PAGER)           \
    X(_NET_WM_STATE_MODAL)                \
    X(_NET_WM_MOVERESIZE)                 \
    X(_GTK_SHOW_WINDOW_MENU)              \
    X(_NET_WM_SYNC_REQUEST)               \
    X(_NET_WM_SYNC_REQUEST_COUNTER)       \
    X(_NET_WM_STATE_DEMANDS_ATTENTION)    \
    X(_NET_WM_WINDOW_TYPE)                \
    X(_NET_WM_WINDOW_TYPE_NORMAL)         \
    X(_NET_WM_WINDOW_TYPE_UTILITY)        \
    X(_NET_WM_WINDOW_TYPE_TOOLTIP)        \
    X(_NET_WM_WINDOW_TYPE_POPUP_MENU)     \
    X(_NET_WM_WINDOW_TYPE_DIALOG)         \
    X(_NET_WM_WINDOW_OPACITY)             \
    X(_NET_WM_ICON)                       \
    X(_NET_FRAME_EXTENTS)                 \
    X(_NET_WM_BYPASS_COMPOSITOR)          \
    X(_NET_SUPPORTED)                     \
    X(_NET_SUPPORTING_WM_CHECK)           \
    X(_NET_ACTIVE_WINDOW)                 \
    X(_MOTIF_WM_HINTS)                    \
    X(_XKB_RULES_NAMES)                   \
    X(RESOURCE_MANAGER)

typedef struct X11Atoms
{
#define X11_ATOM_FIELD(name) xcb_atom_t name;
    X11_ATOM_LIST(X11_ATOM_FIELD)
#undef X11_ATOM_FIELD
} X11Atoms;

/* ------------------------------------------------------------------ */
/* driver state                                                        */
/* ------------------------------------------------------------------ */

typedef struct X11WindowData
{
    xcb_window_t xid;
    xcb_window_t parent;          /* root, or the WM frame after reparenting */
    xcb_gcontext_t gc;
    bool mapped;                  /* MapNotify seen, no UnmapNotify since */

    /* last geometry the server reported (window->w/h hold the request) */
    int cfg_x, cfg_y, cfg_w, cfg_h;
    bool cfg_known;

    /* software framebuffer: XRGB8888, zero copy for SDL_GetWindowSurface */
    uint32_t *pixels;
    int fb_w, fb_h;
    size_t fb_cap; /* bytes behind pixels (headroom for resizes) */
    bool fb_shm;
    xcb_shm_seg_t shm_seg;

    /* GL */
    bool gl_active;
    void *egl_surface;
    xcb_visualid_t visual;        /* sdlop_x11.visual, the GLX config's visual or sdlop_x11.argb_visual */
    uint8_t depth;                /* depth of that visual: sdlop_x11.depth, or 32 for ARGB */
    bool clear_explicit;          /* SDLop_SetWindowClearColor called (opaque even when ARGB) */
    xcb_colormap_t colormap;      /* own colormap for a non-default visual */

    /* state the app has been told about (window->flags may be preset by
     * the core before the request is confirmed, e.g. FULLSCREEN) */
    bool rep_fullscreen, rep_maximized, rep_minimized;
    /* last observed WM state (event on transitions only) */
    bool obs_fullscreen, obs_maximized, obs_iconic;

    /* no-WM emulation (SDL3 "legacy" fullscreen) */
    bool legacy_fullscreen, legacy_maximized;
    SDL_Rect saved_rect;

    bool want_grab;               /* relative mode: pointer grab pending */
    bool mouse_grab;              /* SDL_SetWindowMouseGrab: confine wanted */
    bool keyboard_grab;           /* SDL_SetWindowKeyboardGrab: grab wanted */

    int hit_test_result;          /* SDL_HitTestResult under the pointer */
    bool pending_move;            /* hit-test drag started while unfocused (stock) */
    int16_t pending_move_x, pending_move_y; /* root coordinates of that press */

    /* _NET_WM_SYNC_REQUEST (SDL_HINT_VIDEO_X11_ENABLE_XSYNC_EXT) */
    uint32_t sync_counter;        /* XSync counter, 0 = not used */
    xcb_sync_int64_t sync_value;  /* value of the last request */
    int sync_state;               /* SYNC_IDLE / SYNC_REQUESTED / SYNC_CONFIGURED */
} X11WindowData;

enum
{
    SYNC_IDLE,
    SYNC_REQUESTED,  /* request seen, waiting for the ConfigureNotify */
    SYNC_CONFIGURED  /* configured: the next present updates the counter */
};

typedef struct X11Monitor
{
    char name[64];
    SDL_Rect rect;
    int refresh_mhz;
    bool primary;
    int num_modes;
    SDL_DisplayMode modes[48];
    xcb_randr_mode_t mode_ids[48]; /* RandR mode behind modes[i] */
    xcb_randr_output_t output;     /* the output modes came from (0: no RandR) */
    SDL_DisplayID display_id;
} X11Monitor;

/* a display switched away from its desktop mode (exclusive fullscreen) */
typedef struct X11ModeSave
{
    SDL_DisplayID display_id;
    xcb_randr_mode_t desktop_mode;
} X11ModeSave;

typedef struct X11DeviceData
{
    xcb_connection_t *conn;
    int screen_num;
    xcb_screen_t *screen;
    xcb_window_t root;
    xcb_visualid_t visual;
    uint8_t depth;
    bool fb_format_ok;            /* root visual is 24/32-bit TrueColor XRGB */
    xcb_visualid_t argb_visual;   /* depth-32 TrueColor ARGB8888 visual (SDL_WINDOW_TRANSPARENT), 0 = none */
    uint32_t max_request_bytes;
    X11Atoms atom;
    bool dead;                    /* connection error seen */

    bool has_shm;
    bool has_xkb;
    uint8_t xkb_event_base;
    int32_t xkb_device_id;
    bool detectable_repeat;
    bool has_xi2;
    bool has_xi24; /* XI 2.4: touchpad gesture events */
    bool has_sync;                /* SYNC >= 3.0 (resize sync counters) */
    bool has_shape;               /* SHAPE >= 1.1 (input shapes) */
    xcb_atom_t icc_atom;          /* _ICC_PROFILE, or _ICC_PROFILE_<n> on screen n > 0 */
    uint8_t xi_opcode;
    /* XI2.2 touch sequences: per-finger last position for dx/dy, and
     * the window the sequence started on (SDL3 semantics) */
    struct
    {
        bool active;
        uint16_t source; /* slave device = SDL_TouchID */
        uint32_t detail; /* touch id = SDL_FingerID */
        SDL_Window *window;
        float nx, ny;
    } fingers[16];
    bool has_randr;
    uint8_t randr_event_base;
    X11ModeSave mode_saves[SDLOP_MAX_DISPLAYS];
    int num_mode_saves;
    bool randr_monitors;          /* RandR >= 1.5 */
    bool displays_dirty;

    X11Monitor monitors[SDLOP_MAX_DISPLAYS];
    int num_monitors;
    float content_scale;

    xcb_cursor_t blank_cursor;
    xcb_cursor_t current_cursor;  /* what SDL wants shown (blank when hidden) */
    xcb_cursor_t hit_test_cursors[SDL_HITTEST_RESIZE_LEFT + 1]; /* resize areas, created on demand */
    struct sdlop_xcursor_theme *cursor_theme;
    bool cursor_theme_tried;
    bool render_checked;
    xcb_render_pictformat_t argb_format; /* 0 = no ARGB cursors */
    SDL_Window *confine_window;   /* pointer grabbed by SDL_SetWindowMouseGrab */
    bool has_barriers;            /* XFixes >= 5 pointer barriers */
    SDL_Window *barrier_window;   /* window whose SDL_SetWindowMouseRect is fenced in */
    SDL_Rect barrier_rect;        /* ...in root coordinates */
    xcb_xfixes_barrier_t barriers[4];
    SDL_Window *capture_window;   /* pointer grabbed by SDL_CaptureMouse */
    SDL_Window *keyboard_grab_window;
    Uint64 screensaver_reset_ns;
    SDL_Window *pointer_focus;
    SDL_Window *relative_window;
    bool pointer_grabbed;
    bool warp_relative;           /* no XInput2: warp-to-center fallback */
    int warp_cx, warp_cy;

    xcb_generic_event_t *peeked;  /* event read ahead (autorepeat detection) */
    bool keymap_dirty;
    uint64_t keymap_hash;         /* skip no-op reloads (XTest device switches) */

    SDL_KeyboardID keyboard_id;
    SDL_MouseID mouse_id;
} X11DeviceData;

extern X11DeviceData sdlop_x11;

void x11_dispatch(xcb_generic_event_t *ev);
void x11_PumpEvents(SDLop_VideoDevice *device, int timeout_ms);
void x11_update_displays(bool send_events);

/* accessors implemented in sdlop_x11.c */
xcb_connection_t *SDLOP_X11_GetConnection(void);
xcb_window_t SDLOP_X11_GetRoot(void);
/* dispatch events until pred(userdata) holds or timeout_ms passes */
void SDLOP_X11_PumpUntil(bool (*pred)(void *), void *userdata, int timeout_ms);
int SDLOP_X11_GetScreenNumber(void);
xcb_visualid_t SDLOP_X11_GetVisual(void);
xcb_window_t SDLOP_X11_GetWindowXID(SDL_Window *window);
SDL_Window *SDLOP_X11_WindowFromXID(xcb_window_t xid); /* NULL = not ours */
/* X visual of the window: SDLOP_X11_GetVisual() unless it is an OpenGL window
 * created with the visual of its GLX framebuffer config */
xcb_visualid_t SDLOP_X11_GetWindowVisual(SDL_Window *window);
/* whether windows can use this visual in place of the root visual: TrueColor
 * at the root depth (the window surface and its blits assume that depth) */
bool SDLOP_X11_IsCompatibleVisual(xcb_visualid_t visual);
/* a depth-32 TrueColor ARGB8888 visual (SDL_WINDOW_TRANSPARENT windows) */
bool SDLOP_X11_IsARGBVisual(xcb_visualid_t visual);
/* visual an SDL_WINDOW_OPENGL window should be created with for the current
 * SDL_GL_* attributes, as stock SDL3's X11_GL_GetVisual; 0 = default visual */
xcb_visualid_t SDLOP_X11_GL_ChooseWindowVisual(bool transparent);
void SDLOP_X11_SetGLActive(SDL_Window *window, bool active);
void **SDLOP_X11_GetGLSurfaceSlot(SDL_Window *window);

/* sdlop_x11_gl.c */
void *SDLOP_X11_EGL_GetDisplay(SDLop_VideoDevice *device);
void *SDLOP_X11_EGL_GetConfig(SDLop_VideoDevice *device);
void *SDLOP_X11_EGL_GetWindowSurface(SDLop_VideoDevice *device, SDL_Window *window);
void *SDLOP_X11_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window);
bool SDLOP_X11_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context);
bool SDLOP_X11_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window);
/* after a frame reached the window: answers a pending _NET_WM_SYNC_REQUEST */
void SDLOP_X11_HandlePresent(SDL_Window *window);
void SDLOP_X11_GL_DeleteContext(SDLop_VideoDevice *device, void *context);
SDL_FunctionPointer SDLOP_X11_GL_GetProcAddress(SDLop_VideoDevice *device, const char *proc);
bool SDLOP_X11_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval);
bool SDLOP_X11_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval);
void SDLOP_X11_GL_WindowDestroyed(SDL_Window *window);
void SDLOP_X11_GL_Quit(void);

/* sdlop_x11_vulkan.c */
bool SDLOP_X11_Vulkan_CreateSurface(SDLop_VideoDevice *device, SDL_Window *window, void *instance,
                                    const void *allocator, Uint64 *surface);
const char *const *SDLOP_X11_Vulkan_GetInstanceExtensions(SDLop_VideoDevice *device, Uint32 *count);
bool SDLOP_X11_Vulkan_GetPresentationSupport(SDLop_VideoDevice *device, void *instance,
                                             void *physical_device, Uint32 queue_family);

/* sdlop_x11_clipboard.c */
void SDLOP_X11_Clipboard_Init(void);
void SDLOP_X11_Clipboard_Quit(void);
bool SDLOP_X11_Clipboard_HandleEvent(xcb_generic_event_t *ev); /* true = consumed */
bool SDLOP_X11_SetClipboardData(SDLop_VideoDevice *device);
void *SDLOP_X11_GetClipboardData(SDLop_VideoDevice *device, const char *mime_type, size_t *size);
bool SDLOP_X11_HasClipboardData(SDLop_VideoDevice *device, const char *mime_type);
const char *const *SDLOP_X11_GetTextMimeTypes(SDLop_VideoDevice *device, size_t *num_mime_types);
bool SDLOP_X11_SetPrimarySelectionText(SDLop_VideoDevice *device, const char *text);
char *SDLOP_X11_GetPrimarySelectionText(SDLop_VideoDevice *device);
bool SDLOP_X11_HasPrimarySelectionText(SDLop_VideoDevice *device);

/* sdlop_x11_dnd.c */
/* sdlop_x11_xsettings.c */
void SDLOP_X11_XSettings_Init(void);
void SDLOP_X11_XSettings_Quit(void);
/* true = consumed; *changed is set when the settings changed */
bool SDLOP_X11_XSettings_HandleEvent(xcb_generic_event_t *ev, bool *changed);
bool SDLOP_X11_XSettings_GetInt(const char *name, int *value);
const char *SDLOP_X11_XSettings_GetString(const char *name);

void SDLOP_X11_DnD_Init(void);
void SDLOP_X11_DnD_Quit(void);
bool SDLOP_X11_DnD_HandleEvent(xcb_generic_event_t *ev); /* true = consumed */
void SDLOP_X11_DnD_WindowDestroyed(SDL_Window *window);
void SDLOP_X11_AcceptDragAndDrop(SDL_Window *window, bool accept);

/* sdlop_x11_pen.c - XInput 2 tablets */
void SDLOP_X11_Pen_Init(uint8_t xi_opcode); /* XI 2.2 present */
void SDLOP_X11_Pen_Quit(void);
void SDLOP_X11_Pen_WindowCreated(xcb_window_t xid);
bool SDLOP_X11_Pen_HandleEvent(const xcb_ge_generic_event_t *ge); /* true = consumed */
bool SDLOP_X11_Pen_IsPenDevice(uint16_t deviceid);
/* a core pointer event the master device made from pen input */
bool SDLOP_X11_Pen_FilterCore(xcb_timestamp_t time);

/* sdlop_x11_xim.c - input methods on a private Xlib connection */
bool SDLOP_X11_XIM_Start(SDL_Window *window);
bool SDLOP_X11_XIM_Stop(SDL_Window *window);
bool SDLOP_X11_XIM_UpdateArea(SDL_Window *window);
bool SDLOP_X11_XIM_ClearComposition(SDL_Window *window);
void SDLOP_X11_XIM_Update(void); /* keyboard focus / text input changed */
bool SDLOP_X11_XIM_FilterKey(const xcb_key_press_event_t *kev); /* true = taken by the IM */
void SDLOP_X11_XIM_Pump(void);
int SDLOP_X11_XIM_GetFD(void); /* -1 = none */
void SDLOP_X11_XIM_WindowDestroyed(SDL_Window *window);
void SDLOP_X11_XIM_Quit(void);
/* sdlop_x11.c: a key event the IM passed back (not filtered again) */
void SDLOP_X11_HandleKeyFromIM(const xcb_key_press_event_t *kev);

/* Shared between the split driver TUs (was file-local in sdlop_*). */
SDL_Window *x11_window_from_xid(xcb_window_t xid);
X11WindowData *x11_wdata(SDL_Window *window);
bool x11_confine_pointer(SDL_Window *window);
bool x11_grab_keyboard(SDL_Window *window);
bool x11_grab_pointer(SDL_Window *window);
bool x11_size_locked(SDL_Window *window);
SDL_Rect x11_current_rect(SDL_Window *window);
bool x11_wm_running(void);
bool x11_wm_supports(xcb_atom_t feature);
int x11_get_property32(xcb_window_t w, xcb_atom_t prop, xcb_atom_t type, uint32_t max_items, uint32_t **out);
int x11_get_property_bytes(xcb_window_t w, xcb_atom_t prop, xcb_atom_t type, char **out);
void x11_activate_window(SDL_Window *window);
void x11_cancel_touches(SDL_Window *window);
void x11_destroy_barriers(void);
void x11_fb_fill_clear(SDL_Window *window);
void x11_fb_free(X11WindowData *wd);
void x11_fb_present(SDL_Window *window, const SDL_Rect *rects, int numrects);
void x11_fb_put(X11WindowData *wd, int x, int y, int w, int h);
void x11_handle_button(xcb_button_press_event_t *bev, bool down);
void x11_handle_key(const xcb_key_press_event_t *kev, bool down, bool from_im);
void x11_handle_motion(xcb_motion_notify_event_t *mev);
void x11_handle_xi_event(xcb_ge_generic_event_t *ge, size_t size);
void x11_handle_xkb_event(xcb_generic_event_t *ev);
void x11_refresh_wm_state(SDL_Window *window);
void x11_report_fullscreen(SDL_Window *window, bool on);
void x11_report_maximized(SDL_Window *window, bool on);
void x11_report_minimized(SDL_Window *window, bool on);
void x11_request_net_wm_state(SDL_Window *window, bool add, xcb_atom_t a, xcb_atom_t b);
void x11_select_raw_motion(bool on);
void x11_select_touch(xcb_window_t xid);
void x11_send_client_message(xcb_window_t w, xcb_atom_t type, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3, uint32_t d4);
void x11_send_moveresize(SDL_Window *window, int16_t root_x, int16_t root_y, uint32_t direction);
void x11_send_to_root(X11Event32 *ev);
void x11_set_keyboard_focus(SDL_Window *window);
void x11_set_motif_decorations(SDL_Window *window, bool decorated);
void x11_set_property(xcb_window_t w, xcb_atom_t prop, xcb_atom_t type, uint8_t format, uint32_t count, const void *data);
void x11_set_size_hints(SDL_Window *window, bool lock_size, bool position);
void x11_set_title(SDL_Window *window);
void x11_set_wm_hints(SDL_Window *window);
void x11_set_wm_hints_urgent(SDL_Window *window, bool urgent);
void x11_update_hit_test(SDL_Window *window, int x, int y, bool force);
void x11_warp_to_center(SDL_Window *window);
void x11_write_initial_net_wm_state(SDL_Window *window);
void x11_PumpEvents(SDLop_VideoDevice *device, int timeout_ms);
void x11_dispatch(xcb_generic_event_t *ev);
void x11_flush(void);
void x11_init_randr(void);
void x11_init_xkb(void);
void x11_load_keymap(void);
void x11_sync(void);
void x11_sync_repeat_info(void);
void x11_sync_xkb_state(void);
void x11_update_barriers(void);
void x11_update_displays(bool send_events);

#define NET_WM_MOVERESIZE_MOVE 8

SDL_MouseButtonFlags x11_GetGlobalMouseState(SDLop_VideoDevice *device, float *x, float *y);
bool x11_trigger_hit_test(SDL_Window *window, int16_t root_x, int16_t root_y);
bool x11_CaptureMouse(SDLop_VideoDevice *device, SDL_Window *window);
bool x11_CreateCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
bool x11_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window);
bool x11_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface);
bool x11_FlashWindow(SDLop_VideoDevice *device, SDL_Window *window, SDL_FlashOperation operation);
bool x11_GetWindowBordersSize(SDLop_VideoDevice *device, SDL_Window *window, int *top, int *left, int *bottom, int *right);
bool x11_Init(SDLop_VideoDevice *device);
bool x11_ResizeWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *surface);
bool x11_SetDisplayMode(SDLop_VideoDevice *device, SDLop_Display *display, const SDL_DisplayMode *mode);
bool x11_SetWindowFocusable(SDLop_VideoDevice *device, SDL_Window *window, bool focusable);
bool x11_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window);
bool x11_SetWindowHitTest(SDLop_VideoDevice *device, SDL_Window *window, bool enabled);
bool x11_SetWindowIcon(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *icon);
bool x11_SetWindowKeyboardGrab(SDLop_VideoDevice *device, SDL_Window *window, bool grabbed);
bool x11_SetWindowModal(SDLop_VideoDevice *device, SDL_Window *window, bool modal);
bool x11_SetWindowMouseGrab(SDLop_VideoDevice *device, SDL_Window *window, bool grabbed);
bool x11_SetWindowMouseRect(SDLop_VideoDevice *device, SDL_Window *window);
bool x11_SetWindowOpacity(SDLop_VideoDevice *device, SDL_Window *window, float opacity);
bool x11_SetWindowParent(SDLop_VideoDevice *device, SDL_Window *window, SDL_Window *parent);
bool x11_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window);
bool x11_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled);
bool x11_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window);
bool x11_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window);
bool x11_ShowCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
bool x11_SuspendScreenSaver(SDLop_VideoDevice *device);
bool x11_SyncWindow(SDLop_VideoDevice *device, SDL_Window *window);
bool x11_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects);
bool x11_UpdateWindowShape(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface *shape);
bool x11_WarpMouse(SDLop_VideoDevice *device, SDL_Window *window, float x, float y);
bool x11_WarpMouseGlobal(SDLop_VideoDevice *device, float x, float y);
void *x11_GetWindowICCProfile(SDLop_VideoDevice *device, SDL_Window *window, size_t *size);
void x11_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window);
void x11_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window);
void x11_FreeCursor(SDLop_VideoDevice *device, SDL_Cursor *cursor);
void x11_HideWindow(SDLop_VideoDevice *device, SDL_Window *window);
void x11_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window);
void x11_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window);
void x11_Quit(SDLop_VideoDevice *device);
void x11_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window);
void x11_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window);
void x11_SetWindowAlwaysOnTop(SDLop_VideoDevice *device, SDL_Window *window, bool on_top);
void x11_SetWindowBordered(SDLop_VideoDevice *device, SDL_Window *window, bool bordered);
void x11_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window);
void x11_SetWindowResizable(SDLop_VideoDevice *device, SDL_Window *window, bool resizable);
void x11_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window);
void x11_ShowWindowSystemMenu(SDLop_VideoDevice *device, SDL_Window *window, int x, int y);
void x11_UpdateSizeHints(SDLop_VideoDevice *device, SDL_Window *window);

#endif /* sdlop_x11_internal_h_ */
