/* SDLop - headless GPU GL offload context API. Split from SDL_gl.c
   at its section banner. */
/*
  SDLop - OpenGL context API (dispatches to the video driver, with a
  platform-agnostic headless GPU offload fallback in SDL_gl.c).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"

#ifndef SDLOP_WEB
#include "video/sdlop_gl_offload.h"
#endif


/* current context tracking */
static SDL_GLContext current_context;
static SDL_Window *current_window;
#include "internal/sdlop_gl_internal.h"

#ifndef SDLOP_WEB
/* ------------------------------------------------------------------ */
/* Platform-agnostic headless GPU GL offload (any framebuffer driver) */
/* ------------------------------------------------------------------ */

typedef struct SDLOP_GenericGLCtx
{
    SDLOP_GLOffloadContext *offload_ctx;
    int swap_interval;
    struct SDLOP_GenericGLCtx *next;
} SDLOP_GenericGLCtx;

typedef struct SDLOP_GenericGLWin
{
    SDL_Window *window;
    SDLOP_GLOffloadSurface *surf;
    SDLOP_GenericGLCtx *last_ctx;
    struct SDLOP_GenericGLWin *next;
} SDLOP_GenericGLWin;

static SDLOP_GenericGLCtx *generic_ctxs;
static SDLOP_GenericGLWin *generic_wins;
static bool generic_offload_used;

static SDLOP_GenericGLCtx *find_generic_ctx(SDL_GLContext ctx)
{
    for (SDLOP_GenericGLCtx *c = generic_ctxs; c; c = c->next) {
        if ((SDL_GLContext)c == ctx) {
            return c;
        }
    }
    return NULL;
}

static SDLOP_GenericGLWin *find_generic_win(SDL_Window *window)
{
    for (SDLOP_GenericGLWin *w = generic_wins; w; w = w->next) {
        if (w->window == window) {
            return w;
        }
    }
    return NULL;
}

static SDLOP_GenericGLWin *ensure_generic_win(SDLOP_GenericGLCtx *gctx, SDL_Window *window)
{
    SDLOP_GenericGLWin *gw = find_generic_win(window);
    if (!gw) {
        gw = (SDLOP_GenericGLWin *)calloc(1, sizeof(*gw));
        if (!gw) {
            SDL_OutOfMemory();
            return NULL;
        }
        gw->window = window;
        gw->next = generic_wins;
        generic_wins = gw;
    }
    int w = window->w > 0 ? window->w : 1;
    int h = window->h > 0 ? window->h : 1;
    if (!gw->surf) {
        gw->surf = SDLOP_GLOffload_CreateSurface(gctx->offload_ctx, w, h);
        if (!gw->surf) {
            return NULL;
        }
    } else {
        if (!SDLOP_GLOffload_ResizeSurface(gctx->offload_ctx, &gw->surf, w, h)) {
            return NULL;
        }
    }
    gw->last_ctx = gctx;
    return gw;
}

static bool can_use_generic_gl_offload(void)
{
    if (!sdlop.video ||
        !sdlop.video->CreateWindowFramebuffer ||
        !sdlop.video->UpdateWindowFramebuffer) {
        return false;
    }
    SDLOP_GLOffloadPolicy policy = SDLOP_GLOffload_GetPolicy();
    if (policy == SDLOP_GL_OFFLOAD_NEVER) {
        return false;
    }
    /* A forced offload applies to every platform, including drivers that have
     * their own native GL path (e.g. X11). Otherwise only use the generic path
     * when the driver has no GL support or selected a software visual. */
    if (sdlop.video->GL_CreateContext && policy != SDLOP_GL_OFFLOAD_FORCE &&
        sdlop_glattrs.accelerated_visual != 0) {
        return false;
    }
    if (sdlop_glattrs.accelerated_visual == 0 && policy != SDLOP_GL_OFFLOAD_FORCE) {
        return false;
    }
    return SDLOP_GLOffload_HasHardwareGPU();
}

static SDL_GLContext create_generic_offload_context(SDL_Window *window)
{
    SDLOP_GLOffloadContext *share = NULL;
    if (sdlop_glattrs.share_with_current_context && current_context) {
        SDLOP_GenericGLCtx *cur = find_generic_ctx(current_context);
        if (cur) {
            share = cur->offload_ctx;
        }
    }
    SDLOP_GLOffloadContext *oc = SDLOP_GLOffload_CreateContextAuto(share);
    if (!oc) {
        return NULL;
    }
    SDLOP_GenericGLCtx *gctx = (SDLOP_GenericGLCtx *)calloc(1, sizeof(*gctx));
    if (!gctx) {
        SDLOP_GLOffload_DeleteContext(oc);
        SDL_OutOfMemory();
        return NULL;
    }
    gctx->offload_ctx = oc;
    gctx->swap_interval = 0;
    gctx->next = generic_ctxs;
    generic_ctxs = gctx;
    generic_offload_used = true;

    if (!SDL_GL_MakeCurrent(window, (SDL_GLContext)gctx)) {
        SDL_GL_DestroyContext((SDL_GLContext)gctx);
        return NULL;
    }
    const char *desc = SDLOP_GLOffload_GetGPUDescription();
    SDL_LogInfo(SDL_LOG_CATEGORY_VIDEO,
                "SDLop: OpenGL offload active on %s (%s)",
                sdlop.video ? sdlop.video->name : "?",
                desc ? desc : "hardware GPU");
    return (SDL_GLContext)gctx;
}
#endif /* !SDLOP_WEB */

/* Stock SDL3 answers the framebuffer attributes from the current context
 * (glGetIntegerv, or glGetFramebufferAttachmentParameteriv on the default
 * framebuffer for desktop GL 3+), so an application sees what it actually
 * got rather than what it asked for. Same here for native GL contexts.
 * Without a current context, or when the query fails, SDL_GL_GetAttribute
 * keeps returning the requested value (stock reports 0 / an error then).
 * The headless offload path already stores its realised sizes in
 * sdlop_glattrs when it creates a context. */
#define SDLOP_GL_VERSION_                               0x1F02
#define SDLOP_GL_NO_ERROR_                              0
#define SDLOP_GL_NONE_                                  0
#define SDLOP_GL_FRONT_LEFT_                            0x0400
#define SDLOP_GL_BACK_LEFT_                             0x0402
#define SDLOP_GL_DOUBLEBUFFER_                          0x0C32
#define SDLOP_GL_STEREO_                                0x0C33
#define SDLOP_GL_RED_BITS_                              0x0D52
#define SDLOP_GL_GREEN_BITS_                            0x0D53
#define SDLOP_GL_BLUE_BITS_                             0x0D54
#define SDLOP_GL_ALPHA_BITS_                            0x0D55
#define SDLOP_GL_DEPTH_BITS_                            0x0D56
#define SDLOP_GL_STENCIL_BITS_                          0x0D57
#define SDLOP_GL_ACCUM_RED_BITS_                        0x0D58
#define SDLOP_GL_ACCUM_GREEN_BITS_                      0x0D59
#define SDLOP_GL_ACCUM_BLUE_BITS_                       0x0D5A
#define SDLOP_GL_ACCUM_ALPHA_BITS_                      0x0D5B
#define SDLOP_GL_DEPTH_                                 0x1801
#define SDLOP_GL_STENCIL_                               0x1802
#define SDLOP_GL_SAMPLE_BUFFERS_                        0x80A8
#define SDLOP_GL_SAMPLES_                               0x80A9
#define SDLOP_GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE_       0x8212
#define SDLOP_GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE_     0x8213
#define SDLOP_GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE_      0x8214
#define SDLOP_GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE_     0x8215
#define SDLOP_GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE_     0x8216
#define SDLOP_GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE_   0x8217
#define SDLOP_GL_DRAW_FRAMEBUFFER_BINDING_              0x8CA6
#define SDLOP_GL_DRAW_FRAMEBUFFER_                      0x8CA9
#define SDLOP_GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_    0x8CD0
#define SDLOP_GL_FRAMEBUFFER_                           0x8D40

typedef const unsigned char *(SDLCALL *SDLOP_PFN_glGetString)(unsigned int);
typedef void (SDLCALL *SDLOP_PFN_glGetIntegerv)(unsigned int, int *);
typedef unsigned int (SDLCALL *SDLOP_PFN_glGetError)(void);
typedef void (SDLCALL *SDLOP_PFN_glBindFramebuffer)(unsigned int, unsigned int);
typedef void (SDLCALL *SDLOP_PFN_glGetFramebufferAttachmentParameteriv)(unsigned int, unsigned int, unsigned int,
                                                                         int *);

bool query_realised_attribute(SDL_GLAttr attr, int *value)
{
    if (!current_context || !sdlop.video) {
        return false;
    }
#ifndef SDLOP_WEB
    if (find_generic_ctx(current_context)) {
        return false;
    }
#endif
    unsigned int pname = 0, attachment = 0, attachment_pname = 0;
    bool desktop_only = false;
    switch (attr) {
    case SDL_GL_RED_SIZE:
        pname = SDLOP_GL_RED_BITS_;
        attachment_pname = SDLOP_GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE_;
        break;
    case SDL_GL_GREEN_SIZE:
        pname = SDLOP_GL_GREEN_BITS_;
        attachment_pname = SDLOP_GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE_;
        break;
    case SDL_GL_BLUE_SIZE:
        pname = SDLOP_GL_BLUE_BITS_;
        attachment_pname = SDLOP_GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE_;
        break;
    case SDL_GL_ALPHA_SIZE:
        pname = SDLOP_GL_ALPHA_BITS_;
        attachment_pname = SDLOP_GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE_;
        break;
    case SDL_GL_DEPTH_SIZE:
        pname = SDLOP_GL_DEPTH_BITS_;
        attachment = SDLOP_GL_DEPTH_;
        attachment_pname = SDLOP_GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE_;
        break;
    case SDL_GL_STENCIL_SIZE:
        pname = SDLOP_GL_STENCIL_BITS_;
        attachment = SDLOP_GL_STENCIL_;
        attachment_pname = SDLOP_GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE_;
        break;
    case SDL_GL_BUFFER_SIZE:
    {
        /* no single GL query for this: the sum of the channels, as stock */
        static const SDL_GLAttr channels[4] = { SDL_GL_RED_SIZE, SDL_GL_GREEN_SIZE, SDL_GL_BLUE_SIZE,
                                                SDL_GL_ALPHA_SIZE };
        int sum = 0;
        for (int i = 0; i < 4; i++) {
            int v = 0;
            if (!query_realised_attribute(channels[i], &v)) {
                return false;
            }
            sum += v;
        }
        *value = sum;
        return true;
    }
    case SDL_GL_DOUBLEBUFFER: pname = SDLOP_GL_DOUBLEBUFFER_; desktop_only = true; break;
    case SDL_GL_STEREO: pname = SDLOP_GL_STEREO_; desktop_only = true; break;
    case SDL_GL_ACCUM_RED_SIZE: pname = SDLOP_GL_ACCUM_RED_BITS_; desktop_only = true; break;
    case SDL_GL_ACCUM_GREEN_SIZE: pname = SDLOP_GL_ACCUM_GREEN_BITS_; desktop_only = true; break;
    case SDL_GL_ACCUM_BLUE_SIZE: pname = SDLOP_GL_ACCUM_BLUE_BITS_; desktop_only = true; break;
    case SDL_GL_ACCUM_ALPHA_SIZE: pname = SDLOP_GL_ACCUM_ALPHA_BITS_; desktop_only = true; break;
    case SDL_GL_MULTISAMPLEBUFFERS: pname = SDLOP_GL_SAMPLE_BUFFERS_; break;
    case SDL_GL_MULTISAMPLESAMPLES: pname = SDLOP_GL_SAMPLES_; break;
    default:
        return false;
    }

    SDLOP_PFN_glGetString get_string = (SDLOP_PFN_glGetString)SDL_GL_GetProcAddress("glGetString");
    SDLOP_PFN_glGetIntegerv get_integerv = (SDLOP_PFN_glGetIntegerv)SDL_GL_GetProcAddress("glGetIntegerv");
    SDLOP_PFN_glGetError get_error = (SDLOP_PFN_glGetError)SDL_GL_GetProcAddress("glGetError");
    if (!get_string || !get_integerv || !get_error) {
        SDL_ClearError();
        return false;
    }
    const char *version = (const char *)get_string(SDLOP_GL_VERSION_);
    if (!version) {
        return false;
    }
    const bool es = strncmp(version, "OpenGL ES", 9) == 0;
    if (es && desktop_only) {
        return false; /* no such state in OpenGL ES: the request stands */
    }
    /* drop an error the application left pending, so a failing query below
     * is recognised (stock leaves it there and reports it instead) */
    (void)get_error();

    int result = 0;
    /* stock: desktop GL 3+ asks the default framebuffer's attachments (the
     * *_BITS queries are gone from core profiles); ES and GL 1.x/2.x use
     * glGetIntegerv */
    if (attachment_pname && !es && atoi(version) >= 3) {
        SDLOP_PFN_glGetFramebufferAttachmentParameteriv get_attachment =
            (SDLOP_PFN_glGetFramebufferAttachmentParameteriv)SDL_GL_GetProcAddress(
                "glGetFramebufferAttachmentParameteriv");
        SDLOP_PFN_glBindFramebuffer bind_framebuffer =
            (SDLOP_PFN_glBindFramebuffer)SDL_GL_GetProcAddress("glBindFramebuffer");
        if (!get_attachment) {
            SDL_ClearError();
            return false;
        }
        int bound = 0;
        if (bind_framebuffer) {
            get_integerv(SDLOP_GL_DRAW_FRAMEBUFFER_BINDING_, &bound);
            if (bound != 0) {
                bind_framebuffer(SDLOP_GL_DRAW_FRAMEBUFFER_, 0);
            }
        }
        if (!attachment) {
            int doublebuffer = 1;
            get_integerv(SDLOP_GL_DOUBLEBUFFER_, &doublebuffer);
            attachment = doublebuffer ? SDLOP_GL_BACK_LEFT_ : SDLOP_GL_FRONT_LEFT_;
        }
        /* a default framebuffer without depth / stencil has object type
         * GL_NONE there, and every other query on it is an error */
        int type = -1;
        if (attachment == SDLOP_GL_DEPTH_ || attachment == SDLOP_GL_STENCIL_) {
            get_attachment(SDLOP_GL_FRAMEBUFFER_, attachment, SDLOP_GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_, &type);
        }
        if (type != SDLOP_GL_NONE_) {
            get_attachment(SDLOP_GL_FRAMEBUFFER_, attachment, attachment_pname, &result);
        }
        if (bind_framebuffer && bound != 0) {
            bind_framebuffer(SDLOP_GL_DRAW_FRAMEBUFFER_, (unsigned int)bound);
        }
    } else {
        get_integerv(pname, &result);
    }
    if (get_error() != SDLOP_GL_NO_ERROR_) {
        return false;
    }
    *value = result;
    return true;
}

SDL_FunctionPointer SDL_GL_GetProcAddress(const char *proc)
{
    if (!proc) {
        SDL_SetError("NULL proc name");
        return NULL;
    }
#ifndef SDLOP_WEB
    if (current_context && find_generic_ctx(current_context)) {
        return SDLOP_GLOffload_GetProcAddress(proc);
    }
    if (generic_ctxs && (!sdlop.video || !sdlop.video->GL_GetProcAddress)) {
        return SDLOP_GLOffload_GetProcAddress(proc);
    }
#endif
    if (sdlop.video && sdlop.video->GL_GetProcAddress) {
        return sdlop.video->GL_GetProcAddress(sdlop.video, proc);
    }
    return NULL;
}

SDL_GLContext SDLOP_GL_CurrentContext(void)
{
    return current_context;
}

void SDLOP_GL_NotifyWindowResized(SDL_Window *window)
{
#ifndef SDLOP_WEB
    if (!window) {
        return;
    }
    SDLOP_GenericGLWin *gw = find_generic_win(window);
    if (!gw || !gw->surf) {
        return;
    }
    SDLOP_GenericGLCtx *gctx = current_context ? find_generic_ctx(current_context) : NULL;
    if (!gctx) {
        gctx = gw->last_ctx;
    }
    if (!gctx || !gctx->offload_ctx) {
        return;
    }
    int w = window->w > 0 ? window->w : 1;
    int h = window->h > 0 ? window->h : 1;
    int sw = 0, sh = 0;
    SDLOP_GLOffload_GetSurfaceSize(gw->surf, &sw, &sh);
    if (sw != w || sh != h) {
        if (!SDLOP_GLOffload_ResizeSurface(gctx->offload_ctx, &gw->surf, w, h)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                        "SDLop: failed to resize GL offload surface to %dx%d: %s",
                        w, h, SDL_GetError());
        }
    }
#else
    (void)window;
#endif
}

void SDLOP_GL_NotifyWindowDestroyed(SDL_Window *window)
{
#ifndef SDLOP_WEB
    if (!window) {
        return;
    }
    SDLOP_GenericGLWin **pp = &generic_wins;
    while (*pp) {
        SDLOP_GenericGLWin *gw = *pp;
        if (gw->window == window) {
            *pp = gw->next;
            if (current_window == window) {
                current_window = NULL;
            }
            if (gw->surf) {
                SDLOP_GLOffload_DestroySurface(gw->surf);
            }
            free(gw);
            break;
        }
        pp = &gw->next;
    }
#else
    (void)window;
#endif
}

void SDLOP_GL_Quit(void)
{
#ifndef SDLOP_WEB
    while (generic_wins) {
        SDLOP_GenericGLWin *gw = generic_wins;
        generic_wins = gw->next;
        if (gw->surf) {
            SDLOP_GLOffload_DestroySurface(gw->surf);
        }
        free(gw);
    }
    while (generic_ctxs) {
        SDLOP_GenericGLCtx *gc = generic_ctxs;
        generic_ctxs = gc->next;
        if (gc->offload_ctx) {
            SDLOP_GLOffload_DeleteContext(gc->offload_ctx);
        }
        free(gc);
    }
    current_context = NULL;
    current_window = NULL;
    if (generic_offload_used || (sdlop.video && !sdlop.video->GL_CreateContext)) {
        generic_offload_used = false;
        SDLOP_GLOffload_Shutdown();
    }
#endif
}

bool SDLOP_GL_CanCreateWindow(void)
{
    if (!sdlop.video) {
        return false;
    }
    if (sdlop.video->GL_CreateContext) {
        return true;
    }
    /* A driver that refused for a specific reason (an explicit GPU selector
     * that matched nothing) should have that reason reported, not the generic
     * "not configured in SDL" text. Setting the error here does not change the
     * answer, only what the caller prints. */
    if (sdlop.video == &SDLop_offscreen_device) {
        const char *why = SDLOP_Offscreen_GL_InitError();
        if (why) {
            SDL_SetError("%s", why);
        }
    }
#ifndef SDLOP_WEB
    if (sdlop.video->CreateWindowFramebuffer &&
        SDLOP_GLOffload_GetPolicy() != SDLOP_GL_OFFLOAD_NEVER &&
        SDLOP_GLOffload_HasHardwareGPU()) {
        return true;
    }
#endif
    return false;
}

SDL_GLContext SDL_GL_CreateContext(SDL_Window *window)
{
    if (!window) {
        SDL_SetError("Invalid window");
        return NULL;
    }
    if (!sdlop.video) {
        SDL_SetError("Video subsystem not initialized");
        return NULL;
    }
    init_glattrs();

    if (sdlop.video->GL_CreateContext) {
        void *ctx = sdlop.video->GL_CreateContext(sdlop.video, window);
        if (ctx) {
            if (!SDL_GL_MakeCurrent(window, (SDL_GLContext)ctx)) {
                sdlop.video->GL_DeleteContext(sdlop.video, ctx);
                return NULL;
            }
            return (SDL_GLContext)ctx;
        }
    }

#ifndef SDLOP_WEB
    if (can_use_generic_gl_offload()) {
        return create_generic_offload_context(window);
    }
#endif

    if (!sdlop.video->GL_CreateContext) {
        /* A driver that refused for a specific reason (an explicit GPU
         * selector that matched nothing) already set it at init time; report
         * that instead of burying it under "does not support OpenGL". */
        const char *why = (sdlop.video == &SDLop_offscreen_device) ? SDLOP_Offscreen_GL_InitError() : NULL;
        if (why) {
            SDL_SetError("Video driver '%s': %s", sdlop.video->name, why);
        } else {
            SDL_SetError("Video driver '%s' does not support OpenGL", sdlop.video->name);
        }
    }
    return NULL;
}

bool SDL_GL_MakeCurrent(SDL_Window *window, SDL_GLContext context)
{
    if (!sdlop.video) {
        return SDL_SetError("Video subsystem not initialized");
    }
#ifndef SDLOP_WEB
    if (!context) {
        if (current_context && find_generic_ctx(current_context)) {
            SDLOP_GLOffload_MakeCurrent(NULL, NULL);
            current_context = NULL;
            current_window = NULL;
            return true;
        }
    } else {
        SDLOP_GenericGLCtx *gctx = find_generic_ctx(context);
        if (gctx) {
            if (!window) {
                return SDL_SetError("Invalid window");
            }
            SDLOP_GenericGLWin *gw = ensure_generic_win(gctx, window);
            if (!gw) {
                return false;
            }
            if (!SDLOP_GLOffload_MakeCurrent(gctx->offload_ctx, gw->surf)) {
                return false;
            }
            current_context = context;
            current_window = window;
            return true;
        }
    }
#endif

    if (!sdlop.video->GL_MakeCurrent) {
        return SDL_SetError("Video driver '%s' does not support OpenGL", sdlop.video->name);
    }
    if (!sdlop.video->GL_MakeCurrent(sdlop.video, window, context)) {
        return false;
    }
    current_context = context;
    current_window = context ? window : NULL;
    return true;
}

SDL_Window *SDL_GL_GetCurrentWindow(void)
{
    return current_window;
}

SDL_GLContext SDL_GL_GetCurrentContext(void)
{
    return current_context;
}

bool SDL_GL_SetSwapInterval(int interval)
{
    if (!sdlop.video) {
        return SDL_SetError("Video subsystem not initialized");
    }
#ifndef SDLOP_WEB
    SDLOP_GenericGLCtx *gctx = current_context ? find_generic_ctx(current_context) : NULL;
    if (gctx) {
        gctx->swap_interval = interval;
        return true;
    }
    if (!sdlop.video->GL_SetSwapInterval && generic_ctxs) {
        generic_ctxs->swap_interval = interval;
        return true;
    }
#endif
    if (!sdlop.video->GL_SetSwapInterval) {
        return SDL_SetError("Video driver '%s' does not support OpenGL", sdlop.video->name);
    }
    return sdlop.video->GL_SetSwapInterval(sdlop.video, interval);
}

bool SDL_GL_GetSwapInterval(int *interval)
{
    if (!interval) {
        return SDL_SetError("NULL interval pointer");
    }
    if (!sdlop.video) {
        return SDL_SetError("Video subsystem not initialized");
    }
#ifndef SDLOP_WEB
    SDLOP_GenericGLCtx *gctx = current_context ? find_generic_ctx(current_context) : NULL;
    if (gctx) {
        *interval = gctx->swap_interval;
        return true;
    }
    if (!sdlop.video->GL_GetSwapInterval && generic_ctxs) {
        *interval = generic_ctxs->swap_interval;
        return true;
    }
#endif
    if (!sdlop.video->GL_GetSwapInterval) {
        return SDL_SetError("Video driver '%s' does not support OpenGL", sdlop.video->name);
    }
    return sdlop.video->GL_GetSwapInterval(sdlop.video, interval);
}

bool SDL_GL_SwapWindow(SDL_Window *window)
{
    if (!window) {
        return SDL_SetError("Invalid window");
    }
    if (!sdlop.video) {
        return SDL_SetError("Video subsystem not initialized");
    }
#ifndef SDLOP_WEB
    SDLOP_GenericGLWin *gw = find_generic_win(window);
    SDLOP_GenericGLCtx *gctx = current_context ? find_generic_ctx(current_context) : NULL;
    if (!gctx && gw) {
        gctx = gw->last_ctx;
    }
    if (gctx && gw && gw->surf) {
        int ww = window->w > 0 ? window->w : 1;
        int wh = window->h > 0 ? window->h : 1;
        if (window->surface && (window->surface->w != ww || window->surface->h != wh)) {
            if (sdlop.video->DestroyWindowFramebuffer) {
                sdlop.video->DestroyWindowFramebuffer(sdlop.video, window);
            } else {
                SDL_DestroySurface(window->surface);
                window->surface = NULL;
            }
        }
        if (!window->surface) {
            if (!sdlop.video->CreateWindowFramebuffer ||
                !sdlop.video->CreateWindowFramebuffer(sdlop.video, window, &window->surface)) {
                return false;
            }
        }
        /* an ARGB framebuffer (transparent window) gets GL's alpha */
        const bool keep_alpha = (window->flags & SDL_WINDOW_TRANSPARENT) &&
                                SDL_ISPIXELFORMAT_ALPHA(window->surface->format);
        if (!SDLOP_GLOffload_ReadToARGB8888(gctx->offload_ctx, gw->surf,
                                            window->surface->pixels,
                                            window->surface->pitch,
                                            window->surface->w,
                                            window->surface->h, keep_alpha)) {
            return false;
        }
        SDL_Rect rect = { 0, 0, window->surface->w, window->surface->h };
        if (!sdlop.video->UpdateWindowFramebuffer ||
            !sdlop.video->UpdateWindowFramebuffer(sdlop.video, window, &rect, 1)) {
            return false;
        }
        int sw = 0, sh = 0;
        SDLOP_GLOffload_GetSurfaceSize(gw->surf, &sw, &sh);
        if (sw != ww || sh != wh) {
            if (!SDLOP_GLOffload_ResizeSurface(gctx->offload_ctx, &gw->surf, ww, wh)) {
                return false;
            }
        }
        /* No EXPOSED here. Stock SDL3 does not treat a swap as an expose
         * source (SDL_GL_SwapWindow / SDL_video.c's expose handling), and
         * announcing one per frame is actively harmful: an application that
         * presents from inside its EXPOSED handler -- a common pattern -- then
         * presents again from the event it just queued, and never returns.
         * That is not hypothetical: it made an engine's X11 capture run for 15
         * minutes and never finish. */
        return true;
    }
#endif

    if (!sdlop.video->GL_SwapBuffers) {
        return SDL_SetError("Video driver '%s' does not support OpenGL", sdlop.video->name);
    }
    if (!sdlop.video->GL_SwapBuffers(sdlop.video, window)) {
        return false;
    }
    /* No EXPOSED here either: see the offload branch above. The drivers send it
     * themselves when the platform really exposes the window (an X Expose with
     * count 0, an applied Wayland resize, WM_PAINT on Windows). */
    return true;
}

bool SDL_GL_DestroyContext(SDL_GLContext context)
{
    if (!sdlop.video) {
        return SDL_SetError("Video subsystem has not been initialized");
    }
    if (!context) {
        return SDL_InvalidParamError("context");
    }
#ifndef SDLOP_WEB
    SDLOP_GenericGLCtx *gctx = find_generic_ctx(context);
    if (gctx) {
        if (current_context == context) {
            SDLOP_GLOffload_MakeCurrent(NULL, NULL);
            current_context = NULL;
            current_window = NULL;
        }
        for (SDLOP_GenericGLWin *gw = generic_wins; gw; gw = gw->next) {
            if (gw->last_ctx == gctx) {
                gw->last_ctx = NULL;
            }
        }
        SDLOP_GenericGLCtx **pp = &generic_ctxs;
        while (*pp) {
            if (*pp == gctx) {
                *pp = gctx->next;
                break;
            }
            pp = &(*pp)->next;
        }
        if (gctx->offload_ctx) {
            SDLOP_GLOffload_DeleteContext(gctx->offload_ctx);
        }
        free(gctx);
        return true;
    }
#endif

    if (current_context == context) {
        current_context = NULL;
        current_window = NULL;
    }
    if (sdlop.video && sdlop.video->GL_DeleteContext) {
        sdlop.video->GL_DeleteContext(sdlop.video, context);
    }
    return true;
}
