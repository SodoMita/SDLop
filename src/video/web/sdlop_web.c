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

#include "video/web/sdlop_web_internal.h"

#if SDLOP_WEB

/* What each context this driver created really is. A driver has to answer
 * SDL_GL_GetAttribute() for the context that is *current*, and the attributes
 * the app set are only its last request - they stay behind after a context is
 * destroyed, and a request the driver refused must not read back as granted.
 *
 * A list, not a fixed-size ring: SDL lets an app keep as many live contexts as
 * it likes, and evicting a live entry would make its version report the
 * leftover attributes instead. Entries go away only when their context does. */

WebGLContextInfo *web_gl_contexts;
int web_gl_context_count;
int web_gl_context_capacity;

bool web_gl_context_remember(void *handle, int major, int minor)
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

void web_gl_context_forget(void *handle)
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
int web_gl_context_version(void *handle, int *major, int *minor)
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


int swap_interval;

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

SDL_Scancode scancode_from_code(const char *code)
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
Uint8 sdl_button_from_dom(int dom_button)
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

SDL_Window *focused_window(void)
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

#endif /* SDLOP_WEB */
