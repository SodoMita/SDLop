/*
  SDLop - web (WebAssembly) video driver: WebGL context machinery — the
  context registry, the driver's GL vtable entries and the host ABI's
  GL string/map helpers (SDLOP_WebGL*). Split from sdlop_web.c.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "video/web/sdlop_web_host.h"
#include "video/web/sdlop_web_internal.h"

#if SDLOP_WEB

#include "webgl_glue.h"

#include <stdlib.h>
#include <string.h>

/* What each context this driver created really is. A driver has to answer
 * SDL_GL_GetAttribute() for the context that is *current*, and the attributes
 * the app set are only its last request - they stay behind after a context is
 * destroyed, and a request the driver refused must not read back as granted.
 *
 * A list, not a fixed-size ring: SDL lets an app keep as many live contexts as
 * it likes, and evicting a live entry would make its version report the
 * leftover attributes instead. Entries go away only when their context does. */
typedef struct WebGLContextInfo
{
    void *handle;  /* the SDL_GLContext pointer handed out */
    int major;     /* the ES major version that was realised */
    int minor;
} WebGLContextInfo;

static WebGLContextInfo *web_gl_contexts;
static int web_gl_context_count;
static int web_gl_context_capacity;

void SDLOP_WebGLContextsFreeAll(void)
{
    SDL_free(web_gl_contexts);
    web_gl_contexts = NULL;
    web_gl_context_count = 0;
    web_gl_context_capacity = 0;
}

static bool web_gl_context_remember(void *handle, int major, int minor)
{
    int i;

    for (i = 0; i < web_gl_context_count; i++) {
        if (web_gl_contexts[i].handle == handle) {
            web_gl_contexts[i].major = major;
            web_gl_contexts[i].minor = minor;
            return true;
        }
    }
    if (web_gl_context_count == web_gl_context_capacity) {
        const int capacity = web_gl_context_capacity ? web_gl_context_capacity * 2 : 8;
        WebGLContextInfo *contexts = (WebGLContextInfo *)SDL_realloc(
            web_gl_contexts, (size_t)capacity * sizeof(*contexts));
        if (!contexts) {
            /* out of memory: without an entry the version query would fall
             * through to the requested attributes, reporting a version the
             * driver never realized. Fail instead. */
            return false;
        }
        web_gl_contexts = contexts;
        web_gl_context_capacity = capacity;
    }
    web_gl_contexts[web_gl_context_count].handle = handle;
    web_gl_contexts[web_gl_context_count].major = major;
    web_gl_contexts[web_gl_context_count].minor = minor;
    web_gl_context_count++;
    return true;
}

void SDLOP_WebGLContextForget(void *handle)
{
    int i;

    for (i = 0; i < web_gl_context_count; i++) {
        if (web_gl_contexts[i].handle == handle) {
            web_gl_contexts[i] = web_gl_contexts[web_gl_context_count - 1];
            web_gl_context_count--;
            return;
        }
    }
}

/* 1 when `handle` is a context this driver created and still tracks, 0
 * otherwise */
static int web_gl_context_version(void *handle, int *major, int *minor)
{
    int i;
    if (!handle) {
        return 0;
    }
    for (i = 0; i < web_gl_context_count; i++) {
        if (web_gl_contexts[i].handle == handle) {
            if (major) {
                *major = web_gl_contexts[i].major;
            }
            if (minor) {
                *minor = web_gl_contexts[i].minor;
            }
            return 1;
        }
    }
    return 0;
}

static int swap_interval;


/* ---------------------------------------------------------------- */
/* GL strings: one grow-only slot per (context, queried name)       */
/* ---------------------------------------------------------------- */

/* GL keeps a string valid for as long as the context that returned it lives,
 * so the slots cannot be shared between contexts: creating or destroying a
 * second context must not disturb what the first one handed out. */
typedef struct SDLOP_WebGLStringSlot
{
    int context;   /* runtime context handle */
    GLenum name;   /* GL_VERSION, GL_VENDOR, ... */
    char *text;
    size_t capacity; /* bytes, terminator included */
    struct SDLOP_WebGLStringSlot *next;
} SDLOP_WebGLStringSlot;

static SDLOP_WebGLStringSlot *gl_strings;

#define SDLOP_WEB_GL_STRING_MAX 65535 /* GL strings are tiny; refuse nonsense */

char *SDLOP_WebGLString(int context, int name, int len)
{
    SDLOP_WebGLStringSlot *slot;
    size_t need;

    if (len < 0) {
        len = 0;
    }
    if (len > SDLOP_WEB_GL_STRING_MAX) {
        return NULL;
    }
    need = (size_t)len + 1;

    for (slot = gl_strings; slot; slot = slot->next) {
        if (slot->context == context && (int)slot->name == name) {
            break;
        }
    }
    if (!slot) {
        slot = (SDLOP_WebGLStringSlot *)SDL_calloc(1, sizeof(*slot));
        if (!slot) {
            return NULL;
        }
        slot->context = context;
        slot->name = (GLenum)name;
        slot->next = gl_strings;
        gl_strings = slot;
    }
    if (!slot->text || slot->capacity < need) {
        /* grow in fixed steps so the pointer stays put for the usual case
         * (the same string queried repeatedly) */
        size_t capacity = (need + 63u) & ~(size_t)63u;
        char *text = (char *)SDL_realloc(slot->text, capacity);
        if (!text) {
            return NULL;
        }
        slot->text = text;
        slot->capacity = capacity;
    }
    slot->text[0] = '\0';
    return slot->text;
}

void SDLOP_WebGLStringRelease(int context)
{
    SDLOP_WebGLStringSlot **link = &gl_strings;
    while (*link) {
        SDLOP_WebGLStringSlot *slot = *link;
        if (slot->context == context) {
            *link = slot->next;
            SDL_free(slot->text);
            SDL_free(slot);
        } else {
            link = &slot->next;
        }
    }
}

/* Blocks for emulated buffer mappings. They are tracked so that a mapping the
 * app never unmapped (it forgot glUnmapBuffer, or the context went away with
 * the mapping still live - WebGL has no mapping at all, the runtime copies the
 * range out and back) does not leak the wasm heap: the blocks of *that* context
 * are freed when it is destroyed. Blocks belong to the context that allocated
 * them: another context's live mapping is not this context's to free.
 *
 * A flat array, because a program has a handful of live mappings at most
 * (GLES 3 allows one per buffer object, and real programs hold one or two).
 * The cost of keeping it small is that it is searched linearly, which is fine
 * at this size and keeps the allocation out of the hot path - a mapping is one
 * block and one entry, not a linked-list node. */
typedef struct SDLOP_WebGLMapBlock
{
    void *ptr;
    int size;
    int context; /* the runtime context handle that allocated it */
} SDLOP_WebGLMapBlock;

static SDLOP_WebGLMapBlock *gl_map_blocks;
static int gl_map_block_count;
static int gl_map_block_capacity;

void *SDLOP_WebGLMapAlloc(int context, int size)
{
    void *ptr;

    if (size <= 0) {
        return NULL;
    }
    if (gl_map_block_count == gl_map_block_capacity) {
        const int capacity = gl_map_block_capacity ? gl_map_block_capacity * 2 : 8;
        SDLOP_WebGLMapBlock *blocks = (SDLOP_WebGLMapBlock *)SDL_realloc(
            gl_map_blocks, (size_t)capacity * sizeof(*blocks));
        if (!blocks) {
            return NULL;
        }
        gl_map_blocks = blocks;
        gl_map_block_capacity = capacity;
    }
    ptr = SDL_malloc((size_t)size);
    if (!ptr) {
        return NULL;
    }
    gl_map_blocks[gl_map_block_count].ptr = ptr;
    gl_map_blocks[gl_map_block_count].size = size;
    gl_map_blocks[gl_map_block_count].context = context;
    gl_map_block_count++;
    return ptr;
}

void SDLOP_WebGLMapFree(void *ptr)
{
    int i;

    if (!ptr) {
        return;
    }
    for (i = 0; i < gl_map_block_count; i++) {
        if (gl_map_blocks[i].ptr == ptr) {
            SDL_free(ptr);
            gl_map_blocks[i] = gl_map_blocks[gl_map_block_count - 1];
            gl_map_block_count--;
            return;
        }
    }
    /* not one of ours, or already freed: nothing to do. Calling SDL_free()
     * here would be the double free this lookup exists to avoid. */
}

/* Free the mapping blocks of one (destroyed) context: a mapping that outlived
 * its glUnmapBuffer() would otherwise pin its bytes for the life of the module.
 * Only that context's blocks - another context can still be alive and using
 * its own, and freeing those would hand its glUnmapBuffer() freed heap to copy
 * back into the buffer. */
void SDLOP_WebGLMapReleaseAll(int context)
{
    int i = 0;

    while (i < gl_map_block_count) {
        if (gl_map_blocks[i].context == context) {
            SDL_free(gl_map_blocks[i].ptr);
            gl_map_blocks[i] = gl_map_blocks[gl_map_block_count - 1];
            gl_map_block_count--;
        } else {
            i++;
        }
    }
}


/* ------------------------------------------------------------------ */
/* WebGL                                                               */
/* ------------------------------------------------------------------ */

void *SDLOP_WebGLCreateContext(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
#if defined(SDLOP_WEB_THREADS)
    if (!SDLOP_WebOnMainThread()) {
        SDL_SetError("SDL_GL_CreateContext cannot be called from a worker thread");
        return NULL;
    }
#endif
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        SDL_SetError("No window data");
        return NULL;
    }
    const int major = sdlop_glattrs.major_version;
    const int minor = sdlop_glattrs.minor_version;
    const int profile = sdlop_glattrs.profile_mask;
    if (profile != 0 && profile != SDL_GL_CONTEXT_PROFILE_ES) {
        SDL_SetError("The web video driver only supports OpenGL ES profiles");
        return NULL;
    }
    if (major > 3 || (major == 3 && minor > 0)) {
        SDL_SetError("The web video driver supports OpenGL ES 3.0 at most");
        return NULL;
    }
    if (d->gl_context || (d->sw_context && !d->sw_context_is_app)) {
        /* One canvas holds one WebGL context. A second CreateContext on this
         * window would mint a new host id over the same canvas object - its
         * own registry and error state over shared GL state - and destroying
         * either context would loseContext() the canvas for both. Refuse.
         * The software presenter counts: presenting a surface before any app
         * context exists makes sw_ensure_gl() create one (sw_context with
         * sw_context_is_app false), and that context is already bound to the
         * same canvas. */
        SDL_SetError("This window already has a WebGL context");
        return NULL;
    }
    const bool want_es3 = major >= 3;
    /* ES 3 maps to WebGL 2. Requesting it must select WebGL 2 (and fail
     * honestly if the browser cannot provide it); the runtime never silently
     * downgrades a requested API. The software presenter uses GLES2-compatible
     * shaders and reuses the window's WebGL context when one already exists. */
    const int webgl_major = want_es3 ? 2 : 1;
    int gl = sdlop_host_gl_create(d->host, webgl_major,
                                  sdlop_glattrs.alpha_size > 0,
                                  sdlop_glattrs.depth_size > 0,
                                  sdlop_glattrs.stencil_size > 0,
                                  sdlop_glattrs.multisamplebuffers > 0);
    if (gl <= 0) {
        /* the runtime creates exactly the context it was asked for, or none */
        SDL_SetError("WebGL context creation failed");
        return NULL;
    }
    if (!sdlop_host_gl_make_current(gl)) {
        sdlop_host_gl_destroy(gl);
        SDL_SetError("WebGL make-current failed");
        return NULL;
    }
    /* Report the realized version, not the requested one: requesting ES 2.1
     * still gets WebGL 1 (ES 2.0), and requesting below ES 2.0 still gets
     * ES 2.0. Storing the request would make SDL_GL_GetAttribute() echo an
     * attribute the driver never realized. */
    if (!web_gl_context_remember((void *)(intptr_t)gl,
                                 webgl_major == 2 ? 3 : 2,
                                 0)) {
        /* cannot track the realized version: fail context creation rather
         * than letting SDL_GL_GetAttribute() fall through to the requested
         * attributes and report a version the driver never realized. */
        sdlop_host_gl_destroy(gl);
        SDL_SetError("WebGL context version tracking failed");
        return NULL;
    }
    /* the realized API, not the request: ES 1.x also gets ES 2.0 (the
     * presenter's blit-shader choice reads this) */
    d->gl_major = webgl_major == 2 ? 3 : 2;
    d->gl_context = gl;
    return (void *)(intptr_t)gl;
}

/* Drawable size: what SDL_GetWindowSizeInPixels() and SDL_GetWindowPixelDensity()
 * report, i.e. the canvas backing store. */
void SDLOP_WebGetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h)
{
    (void)device;
    SDLOP_WebWindowPixelSize(window, w, h);
}

/* SDL_GL_GetAttribute() for the version: report the ES version that really is
 * current, not the attributes the app last set. The app sets its request before
 * SDL_GL_CreateContext() and the attributes live on afterwards, so a refused
 * ES 3.1 request would otherwise be reported as the version in use - which is
 * exactly the kind of "silent downgrade" that has an app link ES 3 entry
 * points into a WebGL 1 context. */
bool SDLOP_WebGLGetAttribute(SDLop_VideoDevice *device, SDL_GLAttr attr, int *value)
{
    (void)device;
    int major, minor;
    /* no NULL check here: the only caller, SDL_GL_GetAttribute(), rejects a
     * NULL value pointer before it ever reaches this hook */
    switch (attr) {
    case SDL_GL_CONTEXT_MAJOR_VERSION:
    case SDL_GL_CONTEXT_MINOR_VERSION:
        if (web_gl_context_version(SDLOP_GL_CurrentContext(), &major, &minor)) {
            *value = (attr == SDL_GL_CONTEXT_MAJOR_VERSION) ? major : minor;
            return true;
        }
        return false; /* no context of this driver: the default applies */
    case SDL_GL_CONTEXT_PROFILE_MASK:
        if (web_gl_context_version(SDLOP_GL_CurrentContext(), &major, &minor)) {
            /* WebGL is OpenGL ES, whatever else was asked for */
            *value = SDL_GL_CONTEXT_PROFILE_ES;
            return true;
        }
        return false;
    default:
        return false;
    }
}

bool SDLOP_WebGLMakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context)
{
    (void)device;
    (void)window;
    if (!sdlop_host_gl_make_current((int)(intptr_t)context)) {
        return SDL_SetError("WebGL make-current failed");
    }
    return true;
}

bool SDLOP_WebGLSwapBuffers(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true; /* the browser composites at frame boundaries */
}

void SDLOP_WebGLDeleteContext(SDLop_VideoDevice *device, void *context)
{
    (void)device;
    int gl = (int)(intptr_t)context;
    SDLOP_WebGLContextForget(context);
    sdlop_host_gl_destroy(gl);
    /* the strings of *this* context are not valid any more - the ones another
     * live context handed out still are */
    SDLOP_WebGLStringRelease(gl);
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        WebWindowData *d = (WebWindowData *)w->driverdata;
        if (d && d->gl_context == gl) {
            d->gl_context = 0;
            d->gl_major = 0;
            if (d->sw_context == gl && d->sw_context_is_app) {
                d->sw_context = 0;
                d->sw_context_is_app = false;
                d->sw_gl_ready = false;
                d->sw_tex = d->sw_vbo = d->sw_prog = 0;
            }
        }
    }
}

SDL_FunctionPointer SDLOP_WebVTableGLGetProcAddress(SDLop_VideoDevice *device, const char *proc)
{
    (void)device;
    if (SDLOP_WebGLProcMajor(proc) >= 3) {
        /* An ES 3 entry point exists only on a WebGL 2 context. There is no
         * "probably": with no context current, or one this driver did not
         * create, the answer is NULL. Handing out a pointer that would quietly
         * do nothing lets an app believe it linked ES 3 and run its ES 3 path
         * on a WebGL 1 context - the one failure mode that is impossible to
         * debug from the app side. */
        const int current = sdlop_host_gl_get_current();
        if (!current) {
            return NULL;
        }
        for (SDL_Window *window = sdlop.windows; window; window = window->next) {
            WebWindowData *d = (WebWindowData *)window->driverdata;
            if (d && d->gl_context == current) {
                /* the software presenter's own context is a WebGL 1 context:
                 * it answers only while an app context is not current */
                return d->gl_major >= 3 ? (SDL_FunctionPointer)SDLOP_WebGLGetProcAddress(proc)
                                        : NULL;
            }
        }
        return NULL;
    }
    return (SDL_FunctionPointer)SDLOP_WebGLGetProcAddress(proc);
}

bool SDLOP_WebGLSetSwapInterval(SDLop_VideoDevice *device, int interval)
{
    (void)device;
    swap_interval = interval;
    return true;
}

bool SDLOP_WebGLGetSwapInterval(SDLop_VideoDevice *device, int *interval)
{
    (void)device;
    *interval = swap_interval;
    return true;
}


#endif /* SDLOP_WEB */
