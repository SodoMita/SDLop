/*
  SDLop - web (WebAssembly) video driver.

  Windows map to HTML canvas elements (first window: the page's #canvas,
  extra windows get a canvas of their own); input comes from DOM listeners in
  web/sdlop.mjs, which call the SDLOP_WebOn*() entry points below; OpenGL is
  WebGL1/WebGL2 through the generated trampolines in webgl_glue.c.

  Nothing in here knows about Emscripten: the module is plain wasm32-wasi and
  every host interaction goes through sdlop_web_host.h.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "video/web/sdlop_web_host.h"

#if SDLOP_WEB

#include "webgl_glue.h"

#include <math.h>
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

static void web_gl_context_forget(void *handle)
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

static int swap_interval;

/* ------------------------------------------------------------------ */
/* key mapping (DOM code string -> scancode)                           */
/* ------------------------------------------------------------------ */

struct code_map
{
    const char *code;
    SDL_Scancode scancode;
};

/* clang-format off */
static const struct code_map code_table[] = {
    { "KeyA", SDL_SCANCODE_A }, { "KeyB", SDL_SCANCODE_B }, { "KeyC", SDL_SCANCODE_C },
    { "KeyD", SDL_SCANCODE_D }, { "KeyE", SDL_SCANCODE_E }, { "KeyF", SDL_SCANCODE_F },
    { "KeyG", SDL_SCANCODE_G }, { "KeyH", SDL_SCANCODE_H }, { "KeyI", SDL_SCANCODE_I },
    { "KeyJ", SDL_SCANCODE_J }, { "KeyK", SDL_SCANCODE_K }, { "KeyL", SDL_SCANCODE_L },
    { "KeyM", SDL_SCANCODE_M }, { "KeyN", SDL_SCANCODE_N }, { "KeyO", SDL_SCANCODE_O },
    { "KeyP", SDL_SCANCODE_P }, { "KeyQ", SDL_SCANCODE_Q }, { "KeyR", SDL_SCANCODE_R },
    { "KeyS", SDL_SCANCODE_S }, { "KeyT", SDL_SCANCODE_T }, { "KeyU", SDL_SCANCODE_U },
    { "KeyV", SDL_SCANCODE_V }, { "KeyW", SDL_SCANCODE_W }, { "KeyX", SDL_SCANCODE_X },
    { "KeyY", SDL_SCANCODE_Y }, { "KeyZ", SDL_SCANCODE_Z },
    { "Digit0", SDL_SCANCODE_0 }, { "Digit1", SDL_SCANCODE_1 }, { "Digit2", SDL_SCANCODE_2 },
    { "Digit3", SDL_SCANCODE_3 }, { "Digit4", SDL_SCANCODE_4 }, { "Digit5", SDL_SCANCODE_5 },
    { "Digit6", SDL_SCANCODE_6 }, { "Digit7", SDL_SCANCODE_7 }, { "Digit8", SDL_SCANCODE_8 },
    { "Digit9", SDL_SCANCODE_9 },
    { "F1", SDL_SCANCODE_F1 }, { "F2", SDL_SCANCODE_F2 }, { "F3", SDL_SCANCODE_F3 },
    { "F4", SDL_SCANCODE_F4 }, { "F5", SDL_SCANCODE_F5 }, { "F6", SDL_SCANCODE_F6 },
    { "F7", SDL_SCANCODE_F7 }, { "F8", SDL_SCANCODE_F8 }, { "F9", SDL_SCANCODE_F9 },
    { "F10", SDL_SCANCODE_F10 }, { "F11", SDL_SCANCODE_F11 }, { "F12", SDL_SCANCODE_F12 },
    { "Numpad0", SDL_SCANCODE_KP_0 }, { "Numpad1", SDL_SCANCODE_KP_1 },
    { "Numpad2", SDL_SCANCODE_KP_2 }, { "Numpad3", SDL_SCANCODE_KP_3 },
    { "Numpad4", SDL_SCANCODE_KP_4 }, { "Numpad5", SDL_SCANCODE_KP_5 },
    { "Numpad6", SDL_SCANCODE_KP_6 }, { "Numpad7", SDL_SCANCODE_KP_7 },
    { "Numpad8", SDL_SCANCODE_KP_8 }, { "Numpad9", SDL_SCANCODE_KP_9 },
    { "NumpadAdd", SDL_SCANCODE_KP_PLUS }, { "NumpadSubtract", SDL_SCANCODE_KP_MINUS },
    { "NumpadMultiply", SDL_SCANCODE_KP_MULTIPLY }, { "NumpadDivide", SDL_SCANCODE_KP_DIVIDE },
    { "NumpadDecimal", SDL_SCANCODE_KP_PERIOD }, { "NumpadEnter", SDL_SCANCODE_KP_ENTER },
    { "NumpadEqual", SDL_SCANCODE_KP_EQUALS },
    { "Enter", SDL_SCANCODE_RETURN }, { "Space", SDL_SCANCODE_SPACE },
    { "Tab", SDL_SCANCODE_TAB }, { "Backspace", SDL_SCANCODE_BACKSPACE },
    { "Escape", SDL_SCANCODE_ESCAPE }, { "CapsLock", SDL_SCANCODE_CAPSLOCK },
    { "NumLock", SDL_SCANCODE_NUMLOCKCLEAR }, { "ScrollLock", SDL_SCANCODE_SCROLLLOCK },
    { "ShiftLeft", SDL_SCANCODE_LSHIFT }, { "ShiftRight", SDL_SCANCODE_RSHIFT },
    { "ControlLeft", SDL_SCANCODE_LCTRL }, { "ControlRight", SDL_SCANCODE_RCTRL },
    { "AltLeft", SDL_SCANCODE_LALT }, { "AltRight", SDL_SCANCODE_RALT },
    { "MetaLeft", SDL_SCANCODE_LGUI }, { "MetaRight", SDL_SCANCODE_RGUI },
    { "ArrowUp", SDL_SCANCODE_UP }, { "ArrowDown", SDL_SCANCODE_DOWN },
    { "ArrowLeft", SDL_SCANCODE_LEFT }, { "ArrowRight", SDL_SCANCODE_RIGHT },
    { "Home", SDL_SCANCODE_HOME }, { "End", SDL_SCANCODE_END },
    { "PageUp", SDL_SCANCODE_PAGEUP }, { "PageDown", SDL_SCANCODE_PAGEDOWN },
    { "Insert", SDL_SCANCODE_INSERT }, { "Delete", SDL_SCANCODE_DELETE },
    { "Minus", SDL_SCANCODE_MINUS }, { "Equal", SDL_SCANCODE_EQUALS },
    { "BracketLeft", SDL_SCANCODE_LEFTBRACKET }, { "BracketRight", SDL_SCANCODE_RIGHTBRACKET },
    { "Backslash", SDL_SCANCODE_BACKSLASH }, { "Semicolon", SDL_SCANCODE_SEMICOLON },
    { "Quote", SDL_SCANCODE_APOSTROPHE }, { "Backquote", SDL_SCANCODE_GRAVE },
    { "Comma", SDL_SCANCODE_COMMA }, { "Period", SDL_SCANCODE_PERIOD },
    { "Slash", SDL_SCANCODE_SLASH }, { "PrintScreen", SDL_SCANCODE_PRINTSCREEN },
    { "Pause", SDL_SCANCODE_PAUSE }, { "ContextMenu", SDL_SCANCODE_APPLICATION },
    { "IntlBackslash", SDL_SCANCODE_NONUSBACKSLASH },
};
/* clang-format on */

static SDL_Scancode scancode_from_code(const char *code)
{
    if (!code) {
        return SDL_SCANCODE_UNKNOWN;
    }
    for (size_t i = 0; i < SDL_arraysize(code_table); i++) {
        if (strcmp(code_table[i].code, code) == 0) {
            return code_table[i].scancode;
        }
    }
    return SDL_SCANCODE_UNKNOWN;
}

/* DOM button index -> SDL button (DOM: 0 left, 1 middle, 2 right,
 * 3 back, 4 forward; SDL: LEFT 1, MIDDLE 2, RIGHT 3, X1 4, X2 5) */
static Uint8 sdl_button_from_dom(int dom_button)
{
    switch (dom_button) {
    case 0:
        return SDL_BUTTON_LEFT;
    case 1:
        return SDL_BUTTON_MIDDLE;
    case 2:
        return SDL_BUTTON_RIGHT;
    case 3:
        return SDL_BUTTON_X1;
    case 4:
        return SDL_BUTTON_X2;
    default:
        return (Uint8)(dom_button + 1);
    }
}

/* ------------------------------------------------------------------ */
/* window <-> canvas handle bookkeeping                                */
/* ------------------------------------------------------------------ */

int SDLOP_WebWindowHost(SDL_Window *window)
{
    WebWindowData *d = window ? (WebWindowData *)window->driverdata : NULL;
    return d ? d->host : -1;
}

SDL_Window *SDLOP_WebWindowFromHost(int host)
{
    for (SDL_Window *w = sdlop.windows; w; w = w->next) {
        WebWindowData *d = (WebWindowData *)w->driverdata;
        if (d && d->host == host) {
            return w;
        }
    }
    return NULL;
}

static SDL_Window *focused_window(void)
{
    return sdlop.keyboard_focus ? sdlop.keyboard_focus : sdlop.windows;
}

/* ------------------------------------------------------------------ */
/* arena the runtime copies strings into                               */
/* ------------------------------------------------------------------ */

char *SDLOP_WebScratch(int len)
{
    static char arena[SDLOP_WEB_SCRATCH_SIZE];
    if (len < 0) {
        len = 0;
    }
    if (len >= (int)sizeof(arena)) {
        len = (int)sizeof(arena) - 1;
    }
    arena[len] = '\0';
    return arena;
}

int SDLOP_WebScratchSize(void)
{
    return SDLOP_WEB_SCRATCH_SIZE;
}

char *SDLOP_WebCopyString(const char *text)
{
    size_t len = text ? SDL_strlen(text) : 0;
    if (len >= SDLOP_WEB_SCRATCH_SIZE) {
        len = SDLOP_WEB_SCRATCH_SIZE - 1; /* the arena cannot hold more */
    }
    char *scratch = SDLOP_WebScratch((int)len);
    if (len > 0) {
        SDL_memcpy(scratch, text, len);
    }
    scratch[len] = '\0';
    return scratch;
}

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
/* entry points (called by web/sdlop.mjs)                              */
/*                                                                     */
/* These two are the wasm roots: the host is their only caller, so      */
/* they are what keeps the library (and SDL_main.c) in the link.        */
/* ------------------------------------------------------------------ */

void SDLOP_WebEntry(void)
{
    SDLOP_MainEntry();
}

void SDLOP_WebFrame(void)
{
    SDLOP_MainFrame();
}

/* ------------------------------------------------------------------ */
/* host -> SDL event entry points (called by web/sdlop.mjs)             */
/* ------------------------------------------------------------------ */

void SDLOP_WebOnKey(int down, int repeat, int keycode, int location, int mods, const char *code)
{
    SDL_Scancode sc = scancode_from_code(code);
    if (sc == SDL_SCANCODE_UNKNOWN && keycode == 229) {
        return; /* IME composition key: the browser keeps it */
    }
    /* DOM tells us which modifiers are down; left/right comes from the
     * location of the modifier key itself */
    SDL_Keymod state = SDL_KMOD_NONE;
    if (mods & 1) { /* shift */
        state |= SDL_KMOD_LSHIFT;
    }
    if (mods & 2) { /* ctrl */
        state |= SDL_KMOD_LCTRL;
    }
    if (mods & 4) { /* alt */
        state |= SDL_KMOD_LALT;
    }
    if (mods & 8) { /* meta */
        state |= SDL_KMOD_LGUI;
    }
    if (mods & 16) { /* caps lock: a toggle, so it comes from the page */
        state |= SDL_KMOD_CAPS;
    }
    if (mods & 32) { /* num lock */
        state |= SDL_KMOD_NUM;
    }
    if (mods & 64) { /* scroll lock */
        state |= SDL_KMOD_SCROLL;
    }
    if (location == 2 /* DOM_KEY_LOCATION_RIGHT */) {
        state &= ~(SDL_KMOD_LSHIFT | SDL_KMOD_LCTRL | SDL_KMOD_LALT | SDL_KMOD_LGUI);
        if (mods & 1) {
            state |= SDL_KMOD_RSHIFT;
        }
        if (mods & 2) {
            state |= SDL_KMOD_RCTRL;
        }
        if (mods & 4) {
            state |= SDL_KMOD_RALT;
        }
        if (mods & 8) {
            state |= SDL_KMOD_RGUI;
        }
    }
    /* The DOM's modifier mask is the whole truth, including the locks: it is
     * already updated when the event arrives, so the CapsLock keydown that
     * turns the lock on arrives with the lock on. Assign it (no "keep the old
     * bits") and let SDLOP_SendKeyboardKey() leave the locks alone
     * (sdlop.locks_from_driver) - toggling there as well would flip Caps Lock
     * a second time and report it off. */
    sdlop.modstate = state;
    SDLOP_SendKeyboardKey(down != 0, repeat != 0, sc, (Uint16)keycode, SDLOP_MonotonicNS());
}

void SDLOP_WebOnMouseMove(int win, double x, double y, double dx, double dy)
{
    SDL_Window *w = SDLOP_WebWindowFromHost(win);
    WebWindowData *d = w ? (WebWindowData *)w->driverdata : NULL;
    if (!w || !d) {
        return;
    }
    Uint64 now = SDLOP_MonotonicNS();
    if (d->pointer_locked) {
        SDLOP_SendMouseMotion(0, 0, (float)dx, (float)dy, now);
    } else {
        SDLOP_SendMouseMotion((float)x, (float)y, 0, 0, now);
    }
}

void SDLOP_WebOnMouseButton(int win, int down, int dom_button, double x, double y)
{
    SDL_Window *w = SDLOP_WebWindowFromHost(win);
    if (!w) {
        return;
    }
    sdlop.mouse_x = (float)x;
    sdlop.mouse_y = (float)y;
    SDLOP_SendMouseButton(down != 0, sdl_button_from_dom(dom_button), (float)x, (float)y, SDLOP_MonotonicNS());
}

void SDLOP_WebOnWheel(int win, double dx, double dy, int delta_mode)
{
    (void)win;
    if (delta_mode == 1) { /* DOM_DELTA_LINE */
        dx *= 20.0;
        dy *= 20.0;
    } else if (delta_mode == 2) { /* DOM_DELTA_PAGE */
        dx *= 800.0;
        dy *= 800.0;
    }
    /* DOM: deltaY > 0 scrolls down; SDL3: y negative = down */
    SDLOP_SendMouseWheel((float)-dx, (float)-dy, SDLOP_MonotonicNS());
}

void SDLOP_WebOnPointerLock(int win, int active)
{
    SDL_Window *w = SDLOP_WebWindowFromHost(win);
    WebWindowData *d = w ? (WebWindowData *)w->driverdata : NULL;
    if (!d) {
        return;
    }
    bool locked = active != 0;
    if (locked != d->pointer_locked) {
        d->pointer_locked = locked;
        SDLOP_SendWindowEvent(w, locked ? SDL_EVENT_WINDOW_MOUSE_ENTER : SDL_EVENT_WINDOW_MOUSE_LEAVE, 0, 0);
    }
}

void SDLOP_WebOnFocus(int focused)
{
    SDL_Window *w = focused_window();
    if (w) {
        SDLOP_SendWindowEvent(w, focused ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST, 0, 0);
    }
}

/* The browser tab/window close button fires beforeunload. There is no event
 * pump after the page goes away, so this has to notify watchers synchronously
 * (as stock SDL3 does with SDL_EVENT_TERMINATING). Deliver the window close
 * request the other backends produce for their close button as well, so apps
 * that only handle SDL_EVENT_WINDOW_CLOSE_REQUESTED see it. */
void SDLOP_WebOnBeforeUnload(void)
{
    SDL_Window *w = focused_window();
    if (w) {
        SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
    }
    SDLOP_SendSimpleEvent(SDL_EVENT_TERMINATING);
}

/* The canvas backing store is the window's pixel size, so the software
 * surface has to be reallocated whenever that changes - including when the page
 * changed it, not SDL. */
static bool web_set_surface_size(SDL_Window *window, int width, int height)
{
    if (!window || !window->surface) {
        return true;
    }
    if (width <= 0 || height <= 0) {
        /* Nothing to show: free the pixels and drop the pointer. realloc(p, 0)
         * is allowed to free and return NULL, which would leave a dangling
         * pointer behind. (No caller reaches this today - zero-sized resizes are
         * rejected earlier - but the arithmetic below must not rely on it.) */
        SDL_free(window->surface->pixels);
        window->surface->pixels = NULL;
        window->surface->w = 0;
        window->surface->h = 0;
        window->surface->pitch = 0;
        SDL_SetSurfaceClipRect(window->surface, NULL);
        return true;
    }
    void *pixels = realloc(window->surface->pixels, (size_t)width * 4u * (size_t)height);
    if (!pixels) {
        return SDL_OutOfMemory();
    }
    window->surface->pixels = pixels;
    window->surface->w = width;
    window->surface->h = height;
    window->surface->pitch = width * 4;
    /* A resized surface's old clip rect may extend past the new dimensions.
     * Full-surface fills use it directly, so leaving it stale can write beyond
     * the reallocated pixel buffer when the canvas shrinks. */
    SDL_SetSurfaceClipRect(window->surface, NULL);
    return true;
}

/* The pixels the app draws in, i.e. the canvas backing store: the logical size
 * times the window's pixel ratio (1 unless HIGH_PIXEL_DENSITY, SDL3's rule). */
static void web_window_pixel_size(const SDL_Window *window, int *w, int *h)
{
    const WebWindowData *d = window ? (const WebWindowData *)window->driverdata : NULL;
    const float ratio = (d && d->pixel_ratio > 0.0f) ? d->pixel_ratio : 1.0f;
    *w = (int)(window->w * ratio + 0.5f);
    *h = (int)(window->h * ratio + 0.5f);
}

/* SDL3's window surfaces are sized in pixels, not in logical units. */
static bool web_sync_surface_size(SDL_Window *window)
{
    int pw = 0, ph = 0;
    web_window_pixel_size(window, &pw, &ph);
    if (window->surface && (window->surface->w != pw || window->surface->h != ph)) {
        return web_set_surface_size(window, pw, ph);
    }
    return true;
}

static void web_send_pixel_size(SDL_Window *window)
{
    int pw = 0, ph = 0;
    web_window_pixel_size(window, &pw, &ph);
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, pw, ph);
}

/* The page's canvas is the screen: there is no monitor behind it, so the
 * display follows the canvas' size instead of keeping the size it had when
 * SDL_Init() ran. */
static SDL_DisplayID web_display;
/* the page's devicePixelRatio at SDL_Init(): a window created with
 * SDL_WINDOW_HIGH_PIXEL_DENSITY sizes its backing store by it */
static float web_device_pixel_ratio = 1.0f;

static void web_update_display_size(int width, int height)
{
    if (web_display) {
        SDLOP_SetDisplayDesktopSize(web_display, width, height);
    }
}

/* Which window *is* the screen: host handle 0 is the page's #canvas, every
 * other handle is a canvas the driver made itself and just another element on
 * the page. It cannot be "the first window" either - SDLOP_AddWindow()
 * prepends to sdlop.windows, so that pointer names the newest window. */
static bool web_is_screen_window(const SDL_Window *window)
{
    const WebWindowData *d = window ? (const WebWindowData *)window->driverdata : NULL;
    return d && d->host == 0;
}

/* A resize the page made (its own code, a fullscreen the browser entered or
 * left, a device-pixel-ratio change) rather than one SDL asked for. */
void SDLOP_WebOnResize(int win, int width, int height)
{
    SDL_Window *w = SDLOP_WebWindowFromHost(win);
    if (!w || width <= 0 || height <= 0) {
        return;
    }
    if (w->w == width && w->h == height) {
        return; /* the size SDL already knows: nothing happened */
    }
    w->w = width;
    w->h = height;
    if (!web_sync_surface_size(w)) {
        return;
    }
    if (web_is_screen_window(w)) {
        web_update_display_size(width, height);
    }
    SDLOP_SendWindowEvent(w, SDL_EVENT_WINDOW_RESIZED, width, height);
    web_send_pixel_size(w);
}

/* ------------------------------------------------------------------ */
/* driver implementation                                               */
/* ------------------------------------------------------------------ */

static bool web_Init(SDLop_VideoDevice *device)
{
    (void)device;
#if defined(SDLOP_WEB_THREADS)
    /* The page's DOM belongs to the main instance; a worker has no document
     * (and the host imports are safe stubs there). Fail with a named error
     * instead of letting a stub answer for the driver. */
    if (!SDLOP_WebOnMainThread()) {
        return SDL_SetError("SDL_Init(SDL_INIT_VIDEO) cannot be called from a worker thread");
    }
#endif
    /* the DOM reports the modifier mask (including the lock keys) with every
     * key event, so it decides the locks - see SDLOP_WebOnKey() */
    sdlop.locks_from_driver = true;
    /* #canvas must exist (the test page and the examples provide it); in node
     * there is no DOM at all and SDL_VIDEODRIVER=dummy is used instead */
    if (!sdlop_host_available()) {
        return SDL_SetError("No #canvas element in the document");
    }
    int w = sdlop_host_canvas_width();
    int h = sdlop_host_canvas_height();
    if (w <= 0) {
        w = 1280;
    }
    if (h <= 0) {
        h = 720;
    }
    web_display = SDLOP_AddDisplay("web", w, h, 60000, SDL_ORIENTATION_LANDSCAPE, NULL,
                                   sdlop.init_done);
    /* SDL3's emscripten backend: the desktop mode's pixel density is the page's
     * devicePixelRatio, and the display's content scale is the same number. The
     * bounds stay in CSS pixels - the canvas' logical size - so a window and a
     * display are measured in the same unit. */
    web_device_pixel_ratio = (float)sdlop_host_device_pixel_ratio();
    if (!(web_device_pixel_ratio > 0.0f)) {
        web_device_pixel_ratio = 1.0f;
    }
    if (web_display) {
        /* both without events: nothing has asked yet, and SDL3 does not send a
         * DISPLAY event for the density it starts with */
        SDLOP_SetDisplayPixelDensity(web_display, web_device_pixel_ratio);
        SDLOP_SetDisplayContentScale(web_display, web_device_pixel_ratio);
    }
    return true;
}

static void web_Quit(SDLop_VideoDevice *device)
{
    (void)device;
    while (sdlop.num_displays > 0) {
        SDLOP_DelDisplay(sdlop.displays[sdlop.num_displays - 1].id, false);
    }
    SDL_free(web_gl_contexts);
    web_gl_contexts = NULL;
    web_gl_context_count = 0;
    web_gl_context_capacity = 0;
}

static bool web_CreateWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
#if defined(SDLOP_WEB_THREADS)
    if (!SDLOP_WebOnMainThread()) {
        return SDL_SetError("SDL_CreateWindow cannot be called from a worker thread");
    }
#endif
    WebWindowData *d = (WebWindowData *)calloc(1, sizeof(*d));
    if (!d) {
        return SDL_OutOfMemory();
    }
    int host = sdlop_host_win_create();
    if (host < 0) {
        free(d);
        return SDL_SetError("Could not create a canvas element");
    }
    d->host = host;
    d->owns_canvas = (host != 0); /* handle 0 is the page's #canvas */
    {
        char selector[64];
        sdlop_host_win_get_id(host, selector, sizeof(selector));
        if (!selector[0]) {
            sdlop_host_win_destroy(host);
            free(d);
            return SDL_SetError("Could not identify the WebGPU canvas");
        }
        if (!window->props) {
            window->props = SDL_CreateProperties();
        }
        if (!window->props ||
            !SDL_SetStringProperty(window->props,
                                   SDL_PROP_WINDOW_EMSCRIPTEN_CANVAS_ID_STRING,
                                   selector)) {
            sdlop_host_win_destroy(host);
            free(d);
            return false;
        }
    }
    /* SDL3: only a window that asked for it gets a high-density buffer; the
     * others stay 1:1 and the compositor may upscale them. */
    d->pixel_ratio = (window->flags & SDL_WINDOW_HIGH_PIXEL_DENSITY) ? web_device_pixel_ratio : 1.0f;
    /* SDL_GetWindowDisplayScale(): the scale of the output the window is on,
     * which on the web is the page's ratio (SDL3's emscripten backend reports
     * the same number for the display and for its windows) */
    window->display_scale = web_device_pixel_ratio;
    window->driverdata = d;

    sdlop_host_win_set_size(host, window->w, window->h, d->pixel_ratio);
    sdlop_host_win_listen(host);
    if (web_is_screen_window(window)) {
        /* this window owns the page's canvas - it *is* the screen, and opening
         * a window is the usual way the screen gets its size */
        web_update_display_size(window->w, window->h);
    }
    if (window->title) {
        /* copy, do not strcpy(): a title can be longer than the arena */
        sdlop_host_set_title(SDLOP_WebCopyString(window->title));
    }
    return true;
}

static void web_DestroyWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return;
    }
    if (d->gl_context) {
        web_gl_context_forget((void *)(intptr_t)d->gl_context);
        sdlop_host_gl_destroy(d->gl_context);
        /* the window may go without SDL_GL_DestroyContext(): its GL strings
         * belong to that context and must not outlive it */
        SDLOP_WebGLStringRelease(d->gl_context);
    }
    if (d->sw_context && !d->sw_context_is_app) {
        /* the software presenter never queries a GL string, but its slots are
         * context-scoped state like the app's: drop them with the context */
        sdlop_host_gl_destroy(d->sw_context);
        SDLOP_WebGLStringRelease(d->sw_context);
    }
    const bool was_screen = web_is_screen_window(window);
    sdlop_host_win_destroy(d->host);
    if (was_screen) {
        /* #canvas stays in the page (the runtime does not remove it), so the
         * screen is still the canvas' size, whatever happened to it meanwhile */
        web_update_display_size(sdlop_host_canvas_width(), sdlop_host_canvas_height());
    }
    free(d);
    window->driverdata = NULL;
}

static void web_ShowWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop.keyboard_focus = window;
    sdlop.mouse_focus = window;
    window->flags |= SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
}

static void web_HideWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    window->flags &= ~(SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS);
    if (sdlop.keyboard_focus == window) {
        sdlop.keyboard_focus = NULL;
    }
    if (sdlop.mouse_focus == window) {
        sdlop.mouse_focus = NULL;
    }
}

static bool web_SetWindowTitle(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    sdlop_host_set_title(SDLOP_WebCopyString(window->title));
    return true;
}

static bool web_SetWindowSize(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (d) {
        /* follow the page if the ratio changed under us (a window dragged to
         * another display, a browser zoom): SDL3 re-reads it here too */
        if (window->flags & SDL_WINDOW_HIGH_PIXEL_DENSITY) {
            const float ratio = (float)sdlop_host_device_pixel_ratio();
            if (ratio > 0.0f) {
                d->pixel_ratio = ratio;
            }
        }
        sdlop_host_win_set_size(d->host, window->w, window->h, d->pixel_ratio);
    }
    if (web_is_screen_window(window)) {
        web_update_display_size(window->w, window->h);
    }
    if (!web_sync_surface_size(window)) {
        return false;
    }
    SDLOP_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, window->w, window->h);
    web_send_pixel_size(window);
    return true;
}

static bool web_SetWindowPosition(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true; /* canvas position is CSS's business */
}

static void web_MinimizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void web_MaximizeWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void web_RestoreWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static bool web_SetWindowFullscreen(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    sdlop_host_win_fullscreen(d->host, (window->flags & SDL_WINDOW_FULLSCREEN) != 0);
    return true;
}

static void web_RaiseWindow(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static void web_SetWindowClearColor(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
}

static bool web_SetWindowRelativeMouseMode(SDLop_VideoDevice *device, SDL_Window *window, bool enabled)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    int rc = sdlop_host_win_pointer_lock(d->host, enabled ? 1 : 0);
    if (rc < 0) {
        return SDL_SetError("Pointer %s refused - the browser needs a user gesture",
                            enabled ? "lock" : "unlock");
    }
    return true;
}

static void web_PumpEvents(SDLop_VideoDevice *device, int timeout_ms)
{
    (void)device;
    (void)timeout_ms;
#if defined(SDLOP_WEB_THREADS)
    /* Nothing to pump in a worker: the page's frame loop is the main
     * instance's, and it merges the events workers push through
     * SDL_PushEvent's side queue on every pump (see SDL_events.c). Say so
     * rather than pretending the call did something. */
    if (!SDLOP_WebOnMainThread()) {
        SDL_SetError("SDL_PumpEvents cannot be called from a worker thread");
        return;
    }
#endif
    /* DOM listeners push events directly from the browser event loop */
}

static int web_GetEventFD(SDLop_VideoDevice *device)
{
    (void)device;
    return -1;
}

/* ------------------------------------------------------------------ */
/* software framebuffer (WebGL texture blit)                           */
/* ------------------------------------------------------------------ */

static bool web_CreateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, SDL_Surface **surface)
{
    (void)device;
    int pw = 0, ph = 0;
    web_window_pixel_size(window, &pw, &ph);
    SDL_Surface *s = SDL_CreateSurface(pw, ph, SDL_PIXELFORMAT_ARGB8888);
    if (!s) {
        return false;
    }
    window->surface = s;
    *surface = s;
    return true;
}

/* The presenter's attributes are pinned before the link, so the state it saves
 * and restores around a blit is always these two indices. */
#define SW_ATTRIB_POS 0
#define SW_ATTRIB_UV 1

/* Acquire the presenter's context (or reuse the app's existing one; a canvas
 * has exactly one WebGL context) and make it current. Nothing is drawn with it
 * yet: resources are created inside the app-state save/restore of the blit. */
static bool sw_ensure_gl(SDL_Window *window)
{
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    if (!d->sw_context) {
        if (d->gl_context) {
            /* A canvas cannot be both WebGL1 and WebGL2. Reuse the app's
             * context (and its object-name registry) for the software blitter
             * instead of trying to acquire a second context type. */
            d->sw_context = d->gl_context;
            d->sw_context_is_app = true;
        } else {
            d->sw_context = sdlop_host_gl_create(d->host, 1 /* WebGL1 is enough */, 0, 0, 0, 0);
            if (d->sw_context <= 0) {
                d->sw_context = 0;
                return SDL_SetError("WebGL context creation failed for software rendering");
            }
            d->sw_context_is_app = false;
        }
        d->sw_gl_ready = false;
    }
    if (!sdlop_host_gl_make_current(d->sw_context)) {
        return SDL_SetError("WebGL make-current failed");
    }
    return true;
}

/* First blit: compile the program and upload the quad and its texture. Runs
 * with the app's GL state saved, so the bindings it makes are not the app's. */
static bool sw_create_resources(WebWindowData *d)
{
    static const char *vs_es2 = "attribute vec2 p; attribute vec2 uv; varying vec2 vuv; void main() { vuv = uv; gl_Position = vec4(p, 0.0, 1.0); }";
    static const char *fs_es2 = "precision mediump float; varying vec2 vuv; uniform sampler2D t; void main() { vec4 c = texture2D(t, vuv); gl_FragColor = vec4(c.b, c.g, c.r, 1.0); }";
    static const char *vs_es3 = "#version 300 es\nin vec2 p; in vec2 uv; out vec2 vuv; void main() { vuv = uv; gl_Position = vec4(p, 0.0, 1.0); }";
    /* the window surface is ARGB8888, which little-endian memory stores as
     * B,G,R,A bytes: sample and swap back so red stays red */
    static const char *fs_es3 = "#version 300 es\nprecision mediump float; in vec2 vuv; out vec4 fragColor; uniform sampler2D t; void main() { vec4 c = texture(t, vuv); fragColor = vec4(c.b, c.g, c.r, 1.0); }";
    const bool webgl2 = d->gl_major >= 3;
    const char *vs = webgl2 ? vs_es3 : vs_es2;
    const char *fs = webgl2 ? fs_es3 : fs_es2;
    GLuint v = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(v, 1, &vs, NULL);
    glCompileShader(v);
    GLuint f = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(f, 1, &fs, NULL);
    glCompileShader(f);
    d->sw_prog = glCreateProgram();
    glAttachShader(d->sw_prog, v);
    glAttachShader(d->sw_prog, f);
    glBindAttribLocation(d->sw_prog, SW_ATTRIB_POS, "p");
    glBindAttribLocation(d->sw_prog, SW_ATTRIB_UV, "uv");
    glLinkProgram(d->sw_prog);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint linked = 0;
    glGetProgramiv(d->sw_prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(d->sw_prog);
        d->sw_prog = 0;
        return SDL_SetError("web: the presenter's program failed to link");
    }
    /* the quad lives in a buffer object: glVertexAttribPointer takes an
     * offset into the bound GL_ARRAY_BUFFER, never a client-side array */
    static const float quad[16] = { -1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0 };
    glGenBuffers(1, &d->sw_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, d->sw_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(quad), quad, GL_STATIC_DRAW);
    glGenTextures(1, &d->sw_tex);
    glBindTexture(GL_TEXTURE_2D, d->sw_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    d->sw_gl_ready = true;
    return true;
}

static bool web_UpdateWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    (void)device;
    (void)rects;
    (void)numrects;
    SDL_Surface *s = window->surface;
    if (!s || !s->pixels) {
        return true;
    }
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (!d) {
        return SDL_SetError("No window data");
    }
    /* Which context was current before the presenter touched anything: an app
     * drawing on this window with SDL_WINDOW_OPENGL gets it back at the end. */
    const int previous_gl = sdlop_host_gl_get_current();
    if (!sw_ensure_gl(window)) {
        return false;
    }
    /* The canvas has exactly one WebGL context, and an app's GL context on this
     * window is a handle on that same one. Everything below - the program, the
     * viewport, the texture and buffer bindings, the unpack alignment, the
     * vertex attrib arrays, and the enable bits a full-screen quad must not
     * inherit (depth test, blending, scissor, culling, stencil) - is therefore
     * the app's state: the runtime saves it here and puts it back afterwards,
     * so a blit renders the surface and leaves the app's GL exactly as it was
     * (stock SDL: a window surface and a GL context share a window). */
    sdlop_host_present_begin(d->sw_context, SW_ATTRIB_POS, SW_ATTRIB_UV);

    bool ok = d->sw_gl_ready || sw_create_resources(d);
    if (ok) {
        /* ARGB8888 in memory is little-endian B,G,R,A; WebGL1 has no BGRA upload,
         * so the shader swaps the channels back while blitting */
        glBindTexture(GL_TEXTURE_2D, d->sw_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s->w, s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, s->pixels);
        /* the drawing buffer is the canvas' backing store, so the viewport is
         * the window's pixel size (== s->w at any pixel ratio) */
        glViewport(0, 0, s->w, s->h);
        glUseProgram(d->sw_prog);
        /* fullscreen quad from the VBO, v flipped (surface row 0 = top) */
        glBindBuffer(GL_ARRAY_BUFFER, d->sw_vbo);
        glVertexAttribPointer(SW_ATTRIB_POS, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
        glEnableVertexAttribArray(SW_ATTRIB_POS);
        glVertexAttribPointer(SW_ATTRIB_UV, 2, GL_FLOAT, GL_FALSE, 16, (const void *)(2 * sizeof(float)));
        glEnableVertexAttribArray(SW_ATTRIB_UV);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    sdlop_host_present_end(d->sw_context, previous_gl);
    return ok;
}

static void web_DestroyWindowFramebuffer(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    WebWindowData *d = (WebWindowData *)window->driverdata;
    if (d && d->sw_gl_ready && d->sw_context) {
        const int previous_gl = sdlop_host_gl_get_current();
        if (sdlop_host_gl_make_current(d->sw_context)) {
            glDeleteTextures(1, &d->sw_tex);
            glDeleteBuffers(1, &d->sw_vbo);
            glDeleteProgram(d->sw_prog);
            d->sw_tex = d->sw_vbo = d->sw_prog = 0;
        }
        d->sw_gl_ready = false;
        if (previous_gl && previous_gl != d->sw_context) {
            sdlop_host_gl_make_current(previous_gl);
        }
    }
}

/* ------------------------------------------------------------------ */
/* WebGL                                                               */
/* ------------------------------------------------------------------ */

static void *web_GL_CreateContext(SDLop_VideoDevice *device, SDL_Window *window)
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
static void web_GetWindowSizeInPixels(SDLop_VideoDevice *device, SDL_Window *window, int *w, int *h)
{
    (void)device;
    web_window_pixel_size(window, w, h);
}

/* SDL_GL_GetAttribute() for the version: report the ES version that really is
 * current, not the attributes the app last set. The app sets its request before
 * SDL_GL_CreateContext() and the attributes live on afterwards, so a refused
 * ES 3.1 request would otherwise be reported as the version in use - which is
 * exactly the kind of "silent downgrade" that has an app link ES 3 entry
 * points into a WebGL 1 context. */
static bool web_GL_GetAttribute(SDLop_VideoDevice *device, SDL_GLAttr attr, int *value)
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

static bool web_GL_MakeCurrent(SDLop_VideoDevice *device, SDL_Window *window, void *context)
{
    (void)device;
    (void)window;
    if (!sdlop_host_gl_make_current((int)(intptr_t)context)) {
        return SDL_SetError("WebGL make-current failed");
    }
    return true;
}

static bool web_GL_SwapBuffers(SDLop_VideoDevice *device, SDL_Window *window)
{
    (void)device;
    (void)window;
    return true; /* the browser composites at frame boundaries */
}

static void web_GL_DeleteContext(SDLop_VideoDevice *device, void *context)
{
    (void)device;
    int gl = (int)(intptr_t)context;
    web_gl_context_forget(context);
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

static SDL_FunctionPointer web_GL_GetProcAddress(SDLop_VideoDevice *device, const char *proc)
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

static bool web_GL_SetSwapInterval(SDLop_VideoDevice *device, int interval)
{
    (void)device;
    swap_interval = interval;
    return true;
}

static bool web_GL_GetSwapInterval(SDLop_VideoDevice *device, int *interval)
{
    (void)device;
    *interval = swap_interval;
    return true;
}

SDLop_VideoDevice SDLop_web_device = {
    .name = "web",
    .GetWindowSizeInPixels = web_GetWindowSizeInPixels,
    .Init = web_Init,
    .Quit = web_Quit,
    .CreateWindow = web_CreateWindow,
    .DestroyWindow = web_DestroyWindow,
    .ShowWindow = web_ShowWindow,
    .HideWindow = web_HideWindow,
    .SetWindowTitle = web_SetWindowTitle,
    .SetWindowSize = web_SetWindowSize,
    .SetWindowPosition = web_SetWindowPosition,
    .MinimizeWindow = web_MinimizeWindow,
    .MaximizeWindow = web_MaximizeWindow,
    .RestoreWindow = web_RestoreWindow,
    .SetWindowFullscreen = web_SetWindowFullscreen,
    .RaiseWindow = web_RaiseWindow,
    .SetWindowClearColor = web_SetWindowClearColor,
    .SetWindowRelativeMouseMode = web_SetWindowRelativeMouseMode,
    .PumpEvents = web_PumpEvents,
    .GetEventFD = web_GetEventFD,
    .CreateWindowFramebuffer = web_CreateWindowFramebuffer,
    .UpdateWindowFramebuffer = web_UpdateWindowFramebuffer,
    .DestroyWindowFramebuffer = web_DestroyWindowFramebuffer,
    .GL_CreateContext = web_GL_CreateContext,
    .GL_MakeCurrent = web_GL_MakeCurrent,
    .GL_GetAttribute = web_GL_GetAttribute,
    .GL_SwapBuffers = web_GL_SwapBuffers,
    .GL_DeleteContext = web_GL_DeleteContext,
    .GL_GetProcAddress = web_GL_GetProcAddress,
    .GL_SetSwapInterval = web_GL_SetSwapInterval,
    .GL_GetSwapInterval = web_GL_GetSwapInterval,
    .Vulkan_CreateSurface = NULL, /* no Vulkan on the web */
    .Vulkan_GetInstanceExtensions = NULL,
};

#endif /* SDLOP_WEB */
