/*
  SDLop - web (WebAssembly) video driver internals, shared by the
  sdlop_web*.c translation units (split from sdlop_web.c).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_web_internal_h_
#define sdlop_web_internal_h_

#include "video/web/sdlop_web_host.h"

#if SDLOP_WEB

#include "webgl_glue.h"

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

/* window bookkeeping helpers (sdlop_web_events.c / sdlop_web.c) */
SDL_Window *SDLOP_WebFocusedWindow(void);
bool SDLOP_WebSyncSurfaceSize(SDL_Window *window);
void SDLOP_WebWindowPixelSize(const SDL_Window *window, int *w, int *h);
void SDLOP_WebSendPixelSize(SDL_Window *window);
void SDLOP_WebGLContextsFreeAll(void);
void SDLOP_WebGLContextForget(void *handle);

/* driver vtable pieces implemented in the sibling TUs */
bool SDLOP_WebCreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface);
bool SDLOP_WebUpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects);
void SDLOP_WebDestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window);
void *SDLOP_WebGLCreateContext(SDLop_VideoDevice *device, SDL_Window *window);
bool SDLOP_WebGLMakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context);
bool SDLOP_WebGLGetAttribute(SDLop_VideoDevice *device, SDL_GLAttr attr, int *value);
bool SDLOP_WebGLSwapBuffers(SDLop_VideoDevice *device, SDL_Window *window);
void SDLOP_WebGLDeleteContext(SDLop_VideoDevice *device, void *context);
SDL_FunctionPointer SDLOP_WebVTableGLGetProcAddress(SDLop_VideoDevice *device, const char *proc);
bool SDLOP_WebGLSetSwapInterval(SDLop_VideoDevice *device, int interval);
bool SDLOP_WebGLGetSwapInterval(SDLop_VideoDevice *device, int *interval);
void SDLOP_WebGetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h);

#endif /* SDLOP_WEB */

#endif /* sdlop_web_internal_h_ */
