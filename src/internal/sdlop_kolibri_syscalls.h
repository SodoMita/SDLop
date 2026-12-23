/* SDLop - KolibriOS syscall surface (int 0x40 wrappers).
 *
 * Self-contained on purpose: instead of pulling <sys/ksys.h> from the
 * kolibri-libc SDK (whose copy varies with the kernel revision), this header
 * implements the small syscall surface SDLop needs with inline asm, using the
 * same conventions the KolibriOS SDL2 port (GSoC 2024, sdl-2.30.3-kolibri,
 * Arnav Bhatt) relies on through ksys.h. SysFn numbers follow the KolibriOS
 * wiki. Coordinate packing: SysFn14 (screen size) and SysFn37 (mouse) return
 * the x in the high half and the y in the low half - ksys_pos_t was fixed to
 * that convention in r9784 and the SDL2 port unpacks it the same way.
 *
 * KolibriOS is 32-bit x86 only, so these are guarded by SDLOP_KOS and never
 * compiled elsewhere. The file must stay free of libc includes beyond the SDL
 * ones so the syntax check can build it on any host.
 */
#ifndef sdlop_kolibri_syscalls_h_
#define sdlop_kolibri_syscalls_h_

#include <SDL3/SDL.h>

#ifdef SDLOP_KOS

/* ------------------------------------------------------------------ */
/* raw syscall                                                         */
/* ------------------------------------------------------------------ */

static inline Uint32 SDLOP_KOS_Syscall(Uint32 eax, Uint32 ebx, Uint32 ecx,
                                       Uint32 edx, Uint32 esi, Uint32 edi)
{
    Uint32 ret;
    __asm__ __volatile__("int $0x40"
                         : "=a"(ret)
                         : "a"(eax), "b"(ebx), "c"(ecx), "d"(edx), "S"(esi), "D"(edi)
                         : "memory");
    return ret;
}

/* eax+ebx only (the kernel ignores ecx..edi for these functions) */
static inline Uint32 SDLOP_KOS_Syscall1(Uint32 eax, Uint32 ebx)
{
    Uint32 ret;
    __asm__ __volatile__("int $0x40"
                         : "=a"(ret)
                         : "a"(eax), "b"(ebx)
                         : "memory");
    return ret;
}

/* ------------------------------------------------------------------ */
/* screen and window                                                   */
/* ------------------------------------------------------------------ */

typedef struct SDLOP_KOS_Size
{
    int w;
    int h;
} SDLOP_KOS_Size;

/* SysFn14: screen size (x in the high half, y in the low half) */
static inline SDLOP_KOS_Size SDLOP_KOS_ScreenSize(void)
{
    const Uint32 v = SDLOP_KOS_Syscall(14, 0, 0, 0, 0, 0);
    SDLOP_KOS_Size s;
    s.w = (int)((v >> 16) & 0xFFFF);
    s.h = (int)(v & 0xFFFF);
    return s;
}

/* SysFn48.4: skin (window decoration) height in pixels */
static inline int SDLOP_KOS_SkinHeight(void)
{
    return (int)SDLOP_KOS_Syscall(48, 4, 0, 0, 0, 0);
}

/* SysFn0: define (re)draw the thread's window. Style 0x34 is the skinned
 * window the SDL2 port uses: work-area coordinates + gradient caption;
 * style 0x01 is the plain fullscreen window it switches to for
 * SDL_WINDOW_FULLSCREEN. w/h are the OUTER window rectangle - the client
 * (work) area is smaller by the skin, like the SDL2 port's TRUE_WIN sizes. */
#define SDLOP_KOS_WINDOW_STYLE      0x34
#define SDLOP_KOS_WINDOW_STYLE_FS   0x01
#define SDLOP_KOS_WINDOW_BORDER_W   9
#define SDLOP_KOS_WINDOW_BORDER_H   4
static inline void SDLOP_KOS_CreateWindowEx(int x, int y, int w, int h,
                                            Uint32 style, const char *title)
{
    SDLOP_KOS_Syscall(0,
                      (Uint32)(((Uint32)(x) << 16) | (Uint32)(w)),
                      (Uint32)(((Uint32)(y) << 16) | (Uint32)(h)),
                      style,
                      (Uint32)(uintptr_t)title, 0);
}

/* outer size of a window with the given style: the skinned styles subtract
 * caption + borders from the outer rectangle, style 0x01 does not */
static inline int SDLOP_KOS_OuterW(int client_w, Uint32 style)
{
    return (style == SDLOP_KOS_WINDOW_STYLE_FS)
               ? client_w
               : client_w + SDLOP_KOS_WINDOW_BORDER_W;
}

static inline int SDLOP_KOS_OuterH(int client_h, Uint32 style)
{
    return (style == SDLOP_KOS_WINDOW_STYLE_FS)
               ? client_h
               : client_h + SDLOP_KOS_SkinHeight() + SDLOP_KOS_WINDOW_BORDER_H;
}

/* SysFn12.1 / 12.2: begin and end the window redraw */
static inline void SDLOP_KOS_StartDraw(void)
{
    SDLOP_KOS_Syscall(12, 1, 0, 0, 0, 0);
}

static inline void SDLOP_KOS_EndDraw(void)
{
    SDLOP_KOS_Syscall(12, 2, 0, 0, 0, 0);
}

/* SysFn67: move/resize the thread's window */
static inline void SDLOP_KOS_ChangeWindow(int x, int y, int w, int h)
{
    SDLOP_KOS_Syscall(67, (Uint32)x, (Uint32)y, (Uint32)(w << 16) | (Uint32)h, 0, 0);
}

/* SysFn71.1: set the skinned window's caption */
static inline void SDLOP_KOS_SetWindowTitle(const char *title)
{
    SDLOP_KOS_Syscall(71, 1, (Uint32)(uintptr_t)title, 0, 0, 0);
}

/* SysFn7: blit a 24-bit BGR image onto the window's work area.
 * ecx packs (x << 16) | y in work-area coordinates. */
static inline void SDLOP_KOS_DrawBitmap(const void *pixels, int w, int h, int x, int y)
{
    Uint32 block[3];
    block[0] = (Uint32)w;
    block[1] = (Uint32)h;
    block[2] = (Uint32)(uintptr_t)pixels;
    SDLOP_KOS_Syscall(7, (Uint32)(uintptr_t)block,
                      (Uint32)(((Uint32)(x) << 16) | (Uint32)(y)), 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* events                                                              */
/* ------------------------------------------------------------------ */

/* SysFn40: event mask. 0x27 = redraw | keyboard | button | mouse, the mask
 * the SDL2 port installs. */
#define SDLOP_KOS_EVENT_MASK 0x27
static inline void SDLOP_KOS_SetEventMask(Uint32 mask)
{
    SDLOP_KOS_Syscall(40, mask, 0, 0, 0, 0);
}

/* SysFn11: check for an event without blocking (0 = none) */
static inline Uint32 SDLOP_KOS_CheckEvent(void)
{
    return SDLOP_KOS_Syscall(11, 0, 0, 0, 0, 0);
}

/* SysFn10: wait for an event, blocking */
static inline Uint32 SDLOP_KOS_WaitEvent(void)
{
    return SDLOP_KOS_Syscall(10, 0, 0, 0, 0, 0);
}

/* SysFn23: wait for an event with a timeout in 1/100 s */
static inline Uint32 SDLOP_KOS_WaitEventTimeout(int units_100s)
{
    return SDLOP_KOS_Syscall(23, (Uint32)units_100s, 0, 0, 0, 0);
}

/* SysFn2: fetch a key from the keyboard buffer. Returns 0 when the buffer is
 * empty; otherwise the low byte is the key code - the ASCII when the process
 * uses the default mode, or the raw PC scancode with bit 7 set on release
 * after SDLOP_KOS_SetKeyScancodeMode(1). Extended keys arrive as 0xE0/0xE1
 * prefixes followed by their scancodes. */
static inline int SDLOP_KOS_GetKey(void)
{
    const Uint32 v = SDLOP_KOS_Syscall(2, 0, 0, 0, 0, 0);
    if ((v & 0xFF) == 0 && (v & 0x0000FF00) == 0) {
        return 0; /* SysFn2 returns eax=1 with the key, 2 without; both
                     have a zero scancode byte in the modes we use */
    }
    return (int)(v & 0xFF);
}

/* SysFn66.1: 1 makes SysFn2 return raw scancodes (bit 7 = release) */
static inline void SDLOP_KOS_SetKeyScancodeMode(int mode)
{
    SDLOP_KOS_Syscall(66, 1, (Uint32)mode, 0, 0, 0);
}

/* SysFn66.3: control key state (Shift/Ctrl/Alt bits) */
static inline Uint32 SDLOP_KOS_ControlKeyState(void)
{
    return SDLOP_KOS_Syscall(66, 3, 0, 0, 0, 0) & 0xFF;
}
/* SysFn66.3 bit meanings */
#define SDLOP_KOS_CTRL_LSHIFT 0x01
#define SDLOP_KOS_CTRL_RSHIFT 0x02
#define SDLOP_KOS_CTRL_LCTRL  0x04
#define SDLOP_KOS_CTRL_RCTRL  0x08
#define SDLOP_KOS_CTRL_LALT   0x10
#define SDLOP_KOS_CTRL_RALT   0x20

/* SysFn17: fetch a button event (window frame / close button); 0 = none,
 * otherwise the button id in the high byte (1 = close) */
static inline int SDLOP_KOS_GetButton(void)
{
    return (int)(SDLOP_KOS_Syscall(17, 0, 0, 0, 0, 0) >> 8);
}

typedef struct SDLOP_KOS_Point
{
    int x;
    int y;
} SDLOP_KOS_Point;

/* SysFn37.2: mouse position relative to the thread's window work area */
static inline SDLOP_KOS_Point SDLOP_KOS_MouseWindowPos(void)
{
    const Uint32 v = SDLOP_KOS_Syscall(37, 2, 0, 0, 0, 0);
    SDLOP_KOS_Point p;
    p.x = (int)((v >> 16) & 0xFFFF);
    p.y = (int)(v & 0xFFFF);
    return p;
}

/* SysFn37.4: button state. bit0 = left, bit1 = right, bit2 = middle
 * (the bits the SDL2 port tests as KSYS_MOUSE_*_PRESSED). */
static inline Uint32 SDLOP_KOS_MouseButtons(void)
{
    return SDLOP_KOS_Syscall(37, 4, 0, 0, 0, 0);
}
#define SDLOP_KOS_MOUSE_L 0x1
#define SDLOP_KOS_MOUSE_R 0x2
#define SDLOP_KOS_MOUSE_M 0x4

/* ------------------------------------------------------------------ */
/* time                                                                */
/* ------------------------------------------------------------------ */

/* SysFn5: sleep, in 1/100 s units */
static inline void SDLOP_KOS_Delay100(int units_100s)
{
    SDLOP_KOS_Syscall(5, (Uint32)units_100s, 0, 0, 0, 0);
}

/* SysFn26.9: uptime in 1/100 s ticks. Monotonic since boot. 10 ms
 * granularity - ksys.h's _ksys_get_ns_count() is finer, but its encoding
 * moved between kernel revisions; switch to it when the real toolchain
 * lands and leave this as the floor. */
static inline Uint64 SDLOP_KOS_Ticks100(void)
{
    return (Uint64)SDLOP_KOS_Syscall(26, 9, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* memory, DLLs, threads                                               */
/* ------------------------------------------------------------------ */

/* SysFn68.12 / 68.13: allocate / free from the application heap */
static inline void *SDLOP_KOS_Alloc(Uint32 bytes)
{
    return (void *)(uintptr_t)SDLOP_KOS_Syscall(68, 12, bytes, 0, 0, 0);
}

static inline void SDLOP_KOS_Free(void *p)
{
    SDLOP_KOS_Syscall(68, 13, (Uint32)(uintptr_t)p, 0, 0, 0);
}

/* SysFn68.19 / 68.20: load a DLL / get a procedure address */
static inline void *SDLOP_KOS_LoadDLL(const char *path)
{
    return (void *)(uintptr_t)SDLOP_KOS_Syscall(68, 19, (Uint32)(uintptr_t)path, 0, 0, 0);
}

static inline void *SDLOP_KOS_GetDLLProc(void *dll, const char *name)
{
    return (void *)(uintptr_t)SDLOP_KOS_Syscall(68, 20, (Uint32)(uintptr_t)dll,
                                                (Uint32)(uintptr_t)name, 0, 0);
}

/* SysFn51.1: create a thread in the same address space (entry, stack top) */
static inline int SDLOP_KOS_CreateThread(void (*entry)(void), void *stack_top)
{
    return (int)SDLOP_KOS_Syscall(51, 1, (Uint32)(uintptr_t)entry,
                                  (Uint32)(uintptr_t)stack_top, 0, 0);
}

/* ------------------------------------------------------------------ */
/* clipboard (SysFn54 read / SysFn55 write)                            */
/* ------------------------------------------------------------------ */

/* SysFn54.0: number of clipboard slots */
static inline Uint32 SDLOP_KOS_ClipCount(void)
{
    return SDLOP_KOS_Syscall(54, 0, 0, 0, 0, 0);
}

/* SysFn54.1: size in bytes of slot n */
static inline Uint32 SDLOP_KOS_ClipSlotSize(Uint32 n)
{
    return SDLOP_KOS_Syscall(54, 1, n, 0, 0, 0);
}

/* SysFn54.2: read slot n into buf (caller sized via ClipSlotSize) */
static inline bool SDLOP_KOS_ClipRead(Uint32 n, void *buf)
{
    return SDLOP_KOS_Syscall(54, 2, n, (Uint32)(uintptr_t)buf, 0, 0) != 0;
}

/* SysFn55.2: create a clipboard slot. buffer holds the 12-byte header
 * (handle=0, format, size) followed by the payload. */
static inline bool SDLOP_KOS_ClipWrite(Uint32 total_size, const void *buffer)
{
    return SDLOP_KOS_Syscall(55, 2, total_size, (Uint32)(uintptr_t)buffer, 0, 0) != 0;
}
#define SDLOP_KOS_CLIP_HEADER 12
#define SDLOP_KOS_CLIP_TEXT   1

/* ------------------------------------------------------------------ */
/* file system (SysFn70)                                               */
/* ------------------------------------------------------------------ */

typedef struct SDLOP_KOS_FileOp
{
    Uint32 fn;        /* subfunction */
    Uint32 pos_hi;    /* 64-bit offset, high part */
    Uint32 pos_lo;
    Uint32 count;
    void *buf;
    /* the UTF-8 path (NUL-terminated) follows the struct in memory */
    char path[1];
} SDLOP_KOS_FileOp;

#define SDLOP_KOS_FOP_READ       0
#define SDLOP_KOS_FOP_WRITE      2
#define SDLOP_KOS_FOP_GETATTR    5
#define SDLOP_KOS_FOP_DELETE     8
#define SDLOP_KOS_FOP_MKDIR      9
#define SDLOP_KOS_FOP_RNAME      10

/* Runs a file operation with the given path (copied after the struct) */
static inline Uint32 SDLOP_KOS_FileRun(Uint32 fn, const char *path,
                                       Uint32 pos_hi, Uint32 pos_lo,
                                       Uint32 count, void *buf)
{
    size_t plen = SDL_strlen(path) + 1;
    size_t total = sizeof(SDLOP_KOS_FileOp) + plen;
    SDLOP_KOS_FileOp *fop = (SDLOP_KOS_FileOp *)SDL_malloc(total);
    Uint32 ret;
    if (!fop) {
        return (Uint32)-1;
    }
    fop->fn = fn;
    fop->pos_hi = pos_hi;
    fop->pos_lo = pos_lo;
    fop->count = count;
    fop->buf = buf;
    SDL_memcpy(fop->path, path, plen);
    ret = SDLOP_KOS_Syscall(70, (Uint32)(uintptr_t)fop, 0, 0, 0, 0);
    SDL_free(fop);
    return ret;
}

/* SysFn30.2: current working directory */
static inline void SDLOP_KOS_GetCWD(char *buf, Uint32 size)
{
    SDLOP_KOS_Syscall(30, 2, (Uint32)(uintptr_t)buf, size, 0, 0);
}

/* SysFn63.1: write a byte to the debug board */
static inline void SDLOP_KOS_DebugPutc(char c)
{
    SDLOP_KOS_Syscall(63, 1, (Uint32)(Uint8)c, 0, 0, 0);
}

/* pump window registration (defined in sdlop_kolibri_events.c) */
extern void SDLOP_KOS_SetPumpWindow(SDL_Window *window);

/* answer a kernel redraw event: SysFn12.1 + SysFn0 + SysFn12.2 with the
 * current geometry, then present the framebuffer (sdlop_kolibri.c) */
extern void SDLOP_KOLIBRI_RepaintWindow(void);

#endif /* SDLOP_KOS */

#endif /* sdlop_kolibri_syscalls_h_ */
