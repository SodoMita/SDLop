/* SDLop - shared web driver state/helpers across the split TUs
 * (sdlop_web.c, sdlop_web_events.c, sdlop_web_driver.c, sdlop_web_fb.c,
 * sdlop_web_gl.c). */
#ifndef sdlop_web_internal_h_
#define sdlop_web_internal_h_

#include "internal/sdlop_internal.h"
#include "video/web/sdlop_web_host.h"

#if SDLOP_WEB

#include "webgl_glue.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct WebGLContextInfo
{
    void *handle;  /* the SDL_GLContext pointer handed out */
    int major;     /* the ES major version that was realised */
    int minor;
} WebGLContextInfo;

typedef struct WebWindowData
{
    int host;          /* canvas handle, >= 0 */
    bool owns_canvas;  /* created by us (extra windows) */
    int gl_context;    /* app's WebGL context, 0 if none */
    int gl_major;      /* requested GL ES major for selecting compatible blit shaders */
    int sw_context;    /* internal context for software blits */
    bool sw_context_is_app; /* WebGL2 canvas already has the app's context */
    bool sw_gl_ready;  /* shader/attribs uploaded */
    GLuint sw_tex;
    GLuint sw_prog;
    GLuint sw_vbo;     /* the presenter's quad: WebGL has no client arrays */
    bool pointer_locked;
    /* the page's devicePixelRatio when the window asked for a high-density
     * buffer (SDL_WINDOW_HIGH_PIXEL_DENSITY), else 1: the canvas backing store
     * is w*ratio x h*ratio and the CSS box stays the logical w x h. */
    float pixel_ratio;
} WebWindowData;

extern WebGLContextInfo *web_gl_contexts;
extern int web_gl_context_count;
extern int web_gl_context_capacity;
extern int swap_interval;
extern SDL_DisplayID web_display;
extern float web_device_pixel_ratio;

bool web_gl_context_remember(void *handle, int major, int minor);
void web_gl_context_forget(void *handle);
int web_gl_context_version(void *handle, int *major, int *minor);
SDL_Scancode scancode_from_code(const char *code);
Uint8 sdl_button_from_dom(int dom_button);
SDL_Window *focused_window(void);
bool web_set_surface_size(SDL_Window *window, int width, int height);
void web_window_pixel_size(const SDL_Window *window, int *w, int *h);
bool web_sync_surface_size(SDL_Window *window);
void web_send_pixel_size(SDL_Window *window);
void web_update_display_size(int width, int height);
bool web_is_screen_window(const SDL_Window *window);
bool web_Init(SDLop_VideoDevice *device);
void web_Quit(SDLop_VideoDevice *device);
bool web_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window);
void web_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window);
void web_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window);
void web_HideWindow(SDLop_VideoDevice *device, SDL_Window *window);
bool web_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window);
bool web_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window);
bool web_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window);
void web_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window);
void web_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window);
void web_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window);
bool web_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window);
void web_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window);
void web_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window);
bool web_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled);
void web_PumpEvents(SDLop_VideoDevice *device, int timeout_ms);
int web_GetEventFD(SDLop_VideoDevice *device);
bool web_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface);
bool sw_ensure_gl(SDL_Window *window);
bool sw_create_resources(WebWindowData *d);
bool web_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects);
void web_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window);
void *web_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window);
void web_GetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h);
bool web_GL_GetAttribute(SDLop_VideoDevice *device, SDL_GLAttr attr, int *value);
bool web_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context);
bool web_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window);
void web_GL_DeleteContext(SDLop_VideoDevice *device, void *context);
SDL_FunctionPointer web_GL_GetProcAddress(SDLop_VideoDevice *device, const char *proc);
bool web_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval);
bool web_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval);

#endif /* SDLOP_WEB */

#endif /* sdlop_web_internal_h_ */
