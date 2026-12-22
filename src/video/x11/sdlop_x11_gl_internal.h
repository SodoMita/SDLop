/*
  SDLop - X11 GL/GLX internals shared by sdlop_x11_gl.c and
  sdlop_x11_glx.c. Kept apart from sdlop_x11_internal.h: sdlop_x11_xim.c
  has its own independent Xlib ABI shims under the same names.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_x11_gl_internal_h_
#define sdlop_x11_gl_internal_h_

#include "sdlop_x11_internal.h"
#include "../sdlop_egl_dyn.h" /* SDLOP_HAVE_EGL + EGL types for X11GLContext */

typedef enum X11GLBackend
{
    X11GL_BACKEND_EGL = 1,
    X11GL_BACKEND_GLX
} X11GLBackend;

typedef struct X11GLContext
{
    X11GLBackend backend;
#if SDLOP_HAVE_EGL
    /* EGL */
    EGLContext ctx;
    EGLenum api; /* EGL_OPENGL_API or EGL_OPENGL_ES_API */
#endif
    /* GLX */
    void *glx_ctx; /* GLXContext */
} X11GLContext;

typedef struct _XDisplay XDisplay_;
typedef void *GLXFBConfig_;
extern XDisplay_ *xlib_display;

typedef unsigned long GLXDrawable_;
typedef void *GLXContext_;
typedef void (*GLXProc_)(void);

typedef struct
{
    int type;
    XDisplay_ *display;
    unsigned long resourceid;
    unsigned long serial;
    unsigned char error_code;
    unsigned char request_code;
    unsigned char minor_code;
} XErrorEvent_;
typedef int (*XErrorHandler_)(XDisplay_ *, XErrorEvent_ *);

typedef struct X11GLXState
{
    void *lib;          /* libGL / libGLX: never dlclose-d (TLS, atexit) */
    bool tried;         /* load attempted (result cached for the session) */
    bool usable;        /* display has GLX >= 1.3 */
    XDisplay_ *dpy;     /* == xlib_display while GLX is up */
    int screen;
    bool has_create_context, has_create_context_profile;
    bool has_swap_ext, has_swap_tear, has_swap_mesa, has_swap_sgi;
    bool has_srgb, has_float;
    bool has_es_profile, has_es2_profile;
    bool has_robustness, has_no_error, has_flush_control;

    int (*QueryExtension)(XDisplay_ *, int *, int *);
    int (*QueryVersion)(XDisplay_ *, int *, int *);
    const char *(*QueryExtensionsString)(XDisplay_ *, int);
    GLXFBConfig_ *(*ChooseFBConfig)(XDisplay_ *, int, const int *, int *);
    int (*GetFBConfigAttrib)(XDisplay_ *, GLXFBConfig_, int, int *);
    GLXContext_ (*CreateNewContext)(XDisplay_ *, GLXFBConfig_, int, GLXContext_, int);
    GLXContext_ (*CreateContextAttribsARB)(XDisplay_ *, GLXFBConfig_, GLXContext_, int, const int *);
    void (*DestroyContext)(XDisplay_ *, GLXContext_);
    int (*MakeCurrent)(XDisplay_ *, GLXDrawable_, GLXContext_);
    void (*SwapBuffers)(XDisplay_ *, GLXDrawable_);
    GLXContext_ (*GetCurrentContext)(void);
    GLXDrawable_ (*GetCurrentDrawable)(void);
    GLXProc_ (*GetProcAddress)(const unsigned char *);
    void (*SwapIntervalEXT)(XDisplay_ *, GLXDrawable_, int);
    int (*SwapIntervalMESA)(unsigned int);
    int (*SwapIntervalSGI)(int);

    /* libX11 */
    XErrorHandler_ (*XSetErrorHandler)(XErrorHandler_);
    int (*XSync)(XDisplay_ *, int);
    int (*XFree)(void *);
} X11GLXState;

extern X11GLXState glx;

/* Shared between the split driver TUs. */
XDisplay_ *open_private_xlib_display(void);
bool force_egl(void);
bool glx_MakeCurrent(SDL_Window *window, X11GLContext *glctx);
bool glx_SwapBuffers(SDL_Window *window);
bool glx_init(void);
bool glx_pick_config(xcb_visualid_t visual, GLXFBConfig_ *out, xcb_visualid_t *out_visual, bool prefer_argb);
bool has_extension(const char *list, const char *ext);
extern XDisplay_ *xlib_display;
extern bool glx_no_match;
extern int x11_swap_interval;
extern void *xlib_handle;
void *glx_CreateContext(xcb_visualid_t visual);
void glx_DeleteContext(X11GLContext *glctx);
void glx_Quit(void);


#endif /* sdlop_x11_gl_internal_h_ */
