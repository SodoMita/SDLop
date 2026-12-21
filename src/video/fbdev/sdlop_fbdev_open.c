/* SDLop - fbdev device setup/open. Split from sdlop_fbdev.c at
   its section banners. */
/*
  SDLop - fbdev (Linux framebuffer) video driver.

  Talks to /dev/fbNN with ioctl() + mmap() only: no library and no header
  beyond the kernel uapi ones, so the core keeps its "dlopen everything
  optional" promise and nothing is added to the build probes.

  Console semantics (what makes fbdev a console driver instead of a picture
  on top of someone else's terminal):

    - the framebuffer has exactly one mode, the one the kernel programmed, so
      every window request snaps back to it;
    - the driver owns the VT it was started on: KD_GRAPHICS + K_OFF, so fbcon
      and the console keyboard handler do not draw over the picture and
      Ctrl-C does not reach a shell underneath;
    - switching away (Ctrl+Alt+Fn) puts KD_TEXT, the previous keyboard mode
      and no leftover cursor back, then hands the VT to the kernel;
      switching back retakes the console and asks the app to repaint;
    - quitting restores KD_TEXT, the keyboard mode and VT_AUTO;
    - the software cursor is composited into a private frame, not painted
      straight onto the displayed scanout, so cursor motion cannot expose a
      frame with the pointer missing. The dirty rectangle is copied to the
      card after FBIO_WAITFORVSYNC where the driver supports it.

  It never activates a VT on its own: rendering happens where the user already
  is. SDLOP_FBDEV_VT_SWITCH=1 (or $TTYNO=<n>) opts into activating a VT.
  SDLOP_FBDEV_TAKEOVER=0 disables the console takeover entirely (development
  over a serial console), SDLOP_FBDEV_CONSOLE_KEYS=0 leaves the kernel keyboard
  handler in place (so terminal input keeps working), and
  SDLOP_FBDEV_CURSOR=0 disables the software cursor.

  Headless verification: with SDLOP_FBDEV_DUMP=<file.ppm> the driver opens no
  device and keeps the scanout in RAM (SDLOP_FBDEV_SIZE=WxH, default
  1024x768), dumping every presented frame as binary P6. That is what
  tests/test_fbdev.c runs in CI. SDLOP_FBDEV_PATH points the driver at
  another device node.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_fbdev_internal.h"

#if defined(__linux__)

/* ------------------------------------------------------------------ */
/* Device setup                                                        */
/* ------------------------------------------------------------------ */

bool fbdev_alloc8(Uint8 **slot, size_t *size, size_t bytes)
{
    free(*slot);
    *slot = NULL;
    *size = 0;
    if (bytes == 0) {
        return true;
    }
    *slot = (Uint8 *)calloc(1, bytes);
    if (!*slot) {
        return SDL_OutOfMemory();
    }
    *size = bytes;
    return true;
}

bool fbdev_open_device(const char *path)
{
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;

    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return SDL_SetError("fbdev: cannot open %s: %s", path, strerror(errno));
    }
    if (ioctl(fd, FBIOGET_FSCREENINFO, &fix) < 0) {
        SDL_SetError("fbdev: FBIOGET_FSCREENINFO failed: %s", strerror(errno));
        close(fd);
        return false;
    }
    if (ioctl(fd, FBIOGET_VSCREENINFO, &var) < 0) {
        SDL_SetError("fbdev: FBIOGET_VSCREENINFO failed: %s", strerror(errno));
        close(fd);
        return false;
    }
    if (var.bits_per_pixel != 16 && var.bits_per_pixel != 24 && var.bits_per_pixel != 32) {
        SDL_SetError("fbdev: unsupported colour depth (%u bpp)", var.bits_per_pixel);
        close(fd);
        return false;
    }
    if (var.xres == 0 || var.yres == 0 || var.xres > FBDEV_MAX_DIM || var.yres > FBDEV_MAX_DIM ||
        fix.line_length == 0 || var.yres_virtual == 0) {
        SDL_SetError("fbdev: implausible mode %ux%u (stride %u, virtual height %u)",
                     var.xres, var.yres, fix.line_length, var.yres_virtual);
        close(fd);
        return false;
    }
    const size_t min_pitch = (size_t)var.xres * ((size_t)var.bits_per_pixel / 8u);
    if ((size_t)fix.line_length < min_pitch) {
        SDL_SetError("fbdev: stride %u is too small for %u px at %u bpp",
                     fix.line_length, var.xres, var.bits_per_pixel);
        close(fd);
        return false;
    }
    const Uint64 length = (Uint64)fix.line_length * (Uint64)var.yres_virtual;
    if (length == 0 || length > (Uint64)SIZE_MAX) {
        SDL_SetError("fbdev: unusable scanout size");
        close(fd);
        return false;
    }

    /* validate the layout before believing it: a channel wider than a byte
       would make the shifting below shift by a negative amount, and offsets
       past the pixel would scribble on the next pixel */
    const char *layout_error = NULL;
    if (fix.type != FB_TYPE_PACKED_PIXELS || fix.visual != FB_VISUAL_TRUECOLOR) {
        layout_error = "requires a packed true-colour visual";
    } else if (var.nonstd || var.grayscale) {
        layout_error = "nonstandard or greyscale mode";
    } else if (var.red.msb_right || var.green.msb_right || var.blue.msb_right) {
        layout_error = "reversed channel bit order";
    } else if (!var.red.length || !var.green.length || !var.blue.length) {
        layout_error = "empty RGB channel";
    } else if (var.red.length > 8 || var.green.length > 8 || var.blue.length > 8) {
        layout_error = "channel wider than 8 bits";
    } else if (var.red.offset > var.bits_per_pixel - var.red.length ||
               var.green.offset > var.bits_per_pixel - var.green.length ||
               var.blue.offset > var.bits_per_pixel - var.blue.length) {
        layout_error = "channel extends beyond the pixel";
    }
    if (layout_error) {
        SDL_SetError("fbdev: unusable pixel layout (bpp %u, R%u/%u G%u/%u B%u/%u): %s",
                     var.bits_per_pixel, var.red.offset, var.red.length,
                     var.green.offset, var.green.length, var.blue.offset, var.blue.length,
                     layout_error);
        close(fd);
        return false;
    }

    const Uint32 rm = ((1u << var.red.length) - 1u) << var.red.offset;
    const Uint32 gm = ((1u << var.green.length) - 1u) << var.green.offset;
    const Uint32 bm = ((1u << var.blue.length) - 1u) << var.blue.offset;
    if ((rm & gm) || (rm & bm) || (gm & bm)) {
        close(fd);
        return SDL_SetError("fbdev: overlapping colour channels");
    }

    fbdev.fd = fd;
    SDL_strlcpy(fbdev.path, path, sizeof(fbdev.path));
    fbdev.layout.bpp = (int)var.bits_per_pixel;
    fbdev.layout.bytes = fbdev.layout.bpp / 8;
    fbdev.layout.r_off = (Uint8)var.red.offset;
    fbdev.layout.r_len = (Uint8)var.red.length;
    fbdev.layout.g_off = (Uint8)var.green.offset;
    fbdev.layout.g_len = (Uint8)var.green.length;
    fbdev.layout.b_off = (Uint8)var.blue.offset;
    fbdev.layout.b_len = (Uint8)var.blue.length;
    fbdev.layout.native = (fbdev.layout.bpp == 32 &&
                           var.red.offset == 16 && var.red.length == 8 &&
                           var.green.offset == 8 && var.green.length == 8 &&
                           var.blue.offset == 0 && var.blue.length == 8);

    /* the console may have been left scrolled: the visible window starts at
       (xoffset, yoffset) inside the memory, so present there and nowhere
       else. We never scroll ourselves. */
    if ((Uint64)var.xoffset + var.xres > var.xres_virtual ||
        ((Uint64)var.xoffset + var.xres) * (var.bits_per_pixel / 8u) > fix.line_length ||
        (Uint64)var.yoffset + var.yres > var.yres_virtual ||
        ((Uint64)var.yoffset + var.yres) * fix.line_length > length ||
        (fix.smem_len && length > fix.smem_len) || var.vmode & FB_VMODE_YWRAP) {
        close(fd);
        fbdev.fd = -1;
        return SDL_SetError("fbdev: visible framebuffer or panning offset is out of range");
    }
    fbdev.pan_x = (int)var.xoffset;
    fbdev.pan_y = (int)var.yoffset;
    if (fbdev.pan_x || fbdev.pan_y) {
        fbdev_log("console left scrolled to %dx%d; presenting at that offset",
                  fbdev.pan_x, fbdev.pan_y);
    }

    void *map = mmap(NULL, (size_t)length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        /* the card refuses the mapping but the mode is still ours: keep
           painting in RAM so the app runs, and say so once */
        fbdev_log("mmap of %s failed (%s); frames stay in RAM", path, strerror(errno));
        map = NULL;
    }

    fbdev.scanout.w = (int)var.xres;
    fbdev.scanout.h = (int)var.yres;
    fbdev.scanout.pitch = (size_t)fix.line_length;
    fbdev.scanout.length = (size_t)length;
    fbdev.scanout.mapped = (map != NULL);

    bool ok = true;
    if (map) {
        fbdev.scanout.pixels = (Uint8 *)map;
    } else {
        ok = fbdev_alloc8(&fbdev.ram, &fbdev.ram_size, (size_t)length);
        fbdev.scanout.pixels = fbdev.ram;
        if (ok) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                        "fbdev: %s cannot be mapped; drawing into RAM, nothing will be visible "
                        "(the app still runs and reads its frames back)", path);
        }
    }
    if (!ok || !fbdev_alloc8(&fbdev.frame, &fbdev.frame_size, fbdev.scanout.length)) {
        /* release everything this call took: the mapping, the RAM scanout */
        fbdev_buffers_free();
        close(fd);
        fbdev.fd = -1;
        return false;
    }

    /* refresh rate from the timings; console modes often report 0 pixclock */
    fbdev.refresh_hz = 60;
    if (var.pixclock > 0) {
        const Uint32 htotal = var.left_margin + var.right_margin + var.xres + var.hsync_len;
        const Uint32 vtotal = var.upper_margin + var.lower_margin + var.yres + var.vsync_len;
        if (htotal > 0 && vtotal > 0) {
            const Uint64 pix_hz = 1000000000000ull / (Uint64)var.pixclock;
            const Uint64 hz = pix_hz / ((Uint64)htotal * (Uint64)vtotal);
            if (hz >= 1 && hz <= 240) {
                fbdev.refresh_hz = (Uint32)hz;
            }
        }
    }
    return true;
}

bool fbdev_open_ram(const char *dump_path, int w, int h)
{
    fbdev.fd = -1;
    fbdev.dump = true;
    SDL_strlcpy(fbdev.dump_path, dump_path, sizeof(fbdev.dump_path));
    fbdev.scanout.w = w;
    fbdev.scanout.h = h;
    fbdev.scanout.pitch = (size_t)w * 4u;
    fbdev.scanout.length = (size_t)w * 4u * (size_t)h;
    fbdev.scanout.mapped = false;
    fbdev.layout.bpp = 32;
    fbdev.layout.bytes = 4;
    fbdev.layout.r_off = 16;
    fbdev.layout.r_len = 8;
    fbdev.layout.g_off = 8;
    fbdev.layout.g_len = 8;
    fbdev.layout.b_off = 0;
    fbdev.layout.b_len = 8;
    fbdev.layout.native = true;
    fbdev.refresh_hz = 60;
    if (!fbdev_alloc8(&fbdev.ram, &fbdev.ram_size, fbdev.scanout.length) ||
        !fbdev_alloc8(&fbdev.frame, &fbdev.frame_size, fbdev.scanout.length)) {
        fbdev_buffers_free();
        return false;
    }
    fbdev.scanout.pixels = fbdev.ram;
    return true;
}

#endif /* __linux__ */
