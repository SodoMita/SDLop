/*
  SDLop - fbdev driver internals, shared by the split driver TUs.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef sdlop_fbdev_internal_h_
#define sdlop_fbdev_internal_h_

#include "internal/sdlop_internal.h"
#include "internal/sdlop_vt.h"
#include "../sdlop_xcursor.h"

#if defined(__linux__)

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#if defined(__linux__)
#include <pthread.h>
#include <sys/mman.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <stdarg.h>
#include <sys/sysmacros.h>
#include <linux/vt.h>
#include <linux/fb.h>
#include <sys/signalfd.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <linux/kd.h>
#endif

#define FBDEV_MAX_WINDOWS 8
#define FBDEV_DEFAULT_W 1024
#define FBDEV_DEFAULT_H 768
#define FBDEV_MAX_DIM 16384

typedef struct FBDEV_Scanout
{
    Uint8 *pixels;
    int w, h;
    size_t pitch;
    bool mapped;
    size_t length;
} FBDEV_Scanout;

/* Pixel layout, straight from FBIOGET_VSCREENINFO (validated: only true
   colour, right-aligned, <= 8 bit channels and in-range offsets get here). */
typedef struct FBDEV_PixelLayout
{
    int bpp;                     /* 16, 24 or 32 */
    int bytes;                   /* bpp / 8 */
    Uint8 r_off, g_off, b_off;   /* bit offsets */
    Uint8 r_len, g_len, b_len;   /* channel widths in bits */
    bool native;                 /* XRGB8888, so the copy can be a memcpy */
} FBDEV_PixelLayout;

/* Console (virtual terminal) ownership. */
typedef struct FBDEV_VT
{
    int fd;                 /* /dev/ttyN, -1 when we have no console */
    int num;                /* VT number, 0 when unknown */
    bool refused;          /* another program owns the VT: never touch scanout */
    bool process_mode;      /* VT_PROCESS installed (we acknowledge switches) */
    bool graphics;          /* we set KD_GRAPHICS */
    bool kb_off;            /* we set K_OFF (only with a keyboard of our own) */
    bool raw_attached;      /* raw input delivers our key events */
    bool active;            /* our VT is the one on screen */
    int saved_kbmode;       /* -1 when unknown */
    int rel_sig, acq_sig;   /* 0 when no signal could be claimed */
    struct sigaction old_rel, old_acq;
    bool handlers_installed;
    int signal_fd;          /* signalfd over both signals, -1 if none */
    sigset_t saved_mask;
    bool mask_saved;
} FBDEV_VT;

typedef struct FBDEV_WindowRecord
{
    SDL_Window *window;
    bool visible;
} FBDEV_WindowRecord;

typedef struct FBDEV_DeviceData
{
    int fd;
    char path[256];
    FBDEV_Scanout scanout;
    Uint8 *ram;               /* owns scanout.pixels when the card is not mapped */
    size_t ram_size;
    Uint8 *frame;             /* composited window + cursor, published in one blit */
    size_t frame_size;
    SDL_Rect dirty;           /* union of the regions changed in `frame` */
    bool dirty_live;
    bool vsync_tried;
    bool vsync_supported;
    bool shadow_live;         /* a window has presented at least once */
    int pan_x, pan_y;         /* visible window inside the card memory */
    FBDEV_PixelLayout layout;
    bool dump;
    char dump_path[512];
    int dump_frames;
    Uint32 refresh_hz;
    SDL_DisplayID display;
    FBDEV_VT vt;
    SDL_Cursor *cursor;       /* last cursor handed to ShowCursor (not owned) */
    const uint32_t *cursor_image; /* premultiplied ARGB pixels currently drawn */
    uint32_t *cursor_image_owned; /* premultiplied copy of a custom cursor */
    bool cursor_image_ready;
    int cursor_w, cursor_h, cursor_hot_x, cursor_hot_y;
    SDL_Rect cursor_rect;     /* where it is drawn; empty = not on screen */
    float cursor_drawn_x, cursor_drawn_y; /* logical position of that draw */
    bool cursor_enabled;
    bool console_keys;        /* take the console keyboard away from the VT */
    FBDEV_WindowRecord windows[FBDEV_MAX_WINDOWS];
} FBDEV_DeviceData;

extern FBDEV_DeviceData sdlop_fbdev;

/* set by the signal handlers when no signalfd could be created */
extern volatile sig_atomic_t fbdev_vt_rel_pending;
extern volatile sig_atomic_t fbdev_vt_acq_pending;

/* Shared between the split driver TUs. */

#endif /* __linux__ */

/* Shared between the split driver TUs. */
FBDEV_WindowRecord *fbdev_record(SDL_Window *window, bool create);
SDL_Window *fbdev_onscreen_window(void);
bool fbdev_console_visible(void);
bool fbdev_frame_ready(void);
bool fbdev_replace8(const char *name, bool fallback);
bool fbdev_scanout_ready(void);
void fbdev_cursor_draw(void);
void fbdev_cursor_erase(void);
void fbdev_cursor_release_image(void);
void fbdev_cursor_set_image(SDL_Cursor *cursor);
void fbdev_dump_frame(void);
void fbdev_log(const char *fmt, ...);
void fbdev_present_dirty(void);
void fbdev_refresh(void);
void fbdev_repaint(SDL_Window *window, const SDL_Rect *rects, int numrects);
void fbdev_vt_pump(void);
void fbdev_vt_setup(void);
void fbdev_vt_shutdown(void);

#endif /* sdlop_fbdev_internal_h_ */
