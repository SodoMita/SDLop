/* LD_PRELOAD shim: make one regular file look like an Xbox 360 pad's evdev node.
 * Mirrors drivers/input/joystick/xpad.c xpad_abs / xpad_abs_triggers:
 *   ABS_X, ABS_Y (left stick), ABS_RX, ABS_RY (right stick), ABS_Z, ABS_RZ (triggers)
 * No INPUT_PROP_ACCELEROMETER, no gyro. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include <fcntl.h>

static int (*real_open)(const char *, int, ...);
static int fake_fd = -1;

static int is_target(const char *path) { return path && strstr(path, "event42") != NULL; }

static void setbits(unsigned long *bits, int bit) { bits[bit / (8 * sizeof(long))] |= 1ul << (bit % (8 * sizeof(long))); }

int open(const char *path, int flags, ...)
{
    va_list ap; mode_t mode = 0;
    va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    if (!real_open) real_open = dlsym(RTLD_NEXT, "open");
    if (path && strstr(path, "/dev")) fprintf(stderr, "[fakeevdev] open(%s)\n", path);
    if (is_target(path)) { fake_fd = real_open("/tmp/poc/pad.bin", O_RDWR | O_CREAT, 0644); return fake_fd; }
    return real_open(path, flags, mode);
}
int open64(const char *p, int f, ...) __attribute__((alias("open")));
int __open_2(const char *p, int f) { return open(p, f); }
int __open64_2(const char *p, int f) { return open(p, f); }
int openat(int dfd, const char *p, int f, ...)
{
    static int (*real_openat)(int, const char*, int, ...) = 0;
    va_list ap; mode_t m;
    if (!real_openat) real_openat = dlsym(RTLD_NEXT, "openat");
    va_start(ap, f); m = va_arg(ap, mode_t); va_end(ap);
    if (p && strstr(p, "input")) fprintf(stderr, "[fakeevdev] openat(%s)\n", p);
    if (is_target(p)) { fake_fd = ((int(*)(const char*,int,...))real_open)("/tmp/poc/pad.bin", f|O_CREAT, 0644); return fake_fd; }
    return real_openat(dfd, p, f, m);
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap; void *arg; va_start(ap, req); arg = va_arg(ap, void *); va_end(ap);
    if (fd != fake_fd || fd < 0) { errno = EBADF; return -1; }
    fprintf(stderr, "[fakeevdev] ioctl fd=%d req=0x%lx nr=%u size=%u\n", fd, req, _IOC_NR(req), _IOC_SIZE(req));

    if (req == EVIOCGID) { struct input_id *id = arg; id->bustype = BUS_USB; id->vendor = 0x045e; id->product = 0x028e; id->version = 0x0114; return 0; }
    if ((req & ~(unsigned long)0xffUL) == EVIOCGNAME(0)) { strcpy((char *)arg, "Microsoft X-Box 360 pad"); return (int)strlen((char*)arg) + 1; }
    if ((req & ~(unsigned long)0xffUL) == EVIOCGUNIQ(0)) { errno = ENOENT; return -1; }
    if ((req & ~(unsigned long)0xffUL) == EVIOCGPHYS(0)) { errno = ENOENT; return -1; }

    if ((req & ~(unsigned long)0xffUL) == EVIOCGBIT(0, 0)) {
        /* EVIOCGBIT(EV_ABS/EV_KEY/EV_FF) -- the type is encoded in the request.
         * Decode it the way the kernel's _IOC macros do. */
        unsigned type = _IOC_NR(req);
        size_t len = _IOC_SIZE(req);
        unsigned long *bits = arg;
        memset(bits, 0, len);
        if (type == EV_ABS) {
            setbits(bits, ABS_X); setbits(bits, ABS_Y);
            setbits(bits, ABS_RX); setbits(bits, ABS_RY);
            setbits(bits, ABS_Z); setbits(bits, ABS_RZ);
            setbits(bits, ABS_HAT0X); setbits(bits, ABS_HAT0Y);
        } else if (type == EV_KEY) {
            int keys[] = { BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH, BTN_TL, BTN_TR,
                           BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR };
            for (unsigned i = 0; i < sizeof(keys)/sizeof(keys[0]); ++i) setbits(bits, keys[i]);
        } else if (type == EV_FF) {
            setbits(bits, FF_RUMBLE);
        }
        return 0;
    }
    if ((req & ~(unsigned long)0xffUL) == EVIOCGPROP(0)) { memset(arg, 0, _IOC_SIZE(req)); return 0; }
    if ((req & ~(unsigned long)0xffUL) == EVIOCGKEY(0)) { memset(arg, 0, _IOC_SIZE(req)); return 0; }
    if ((req & ~(unsigned long)0x3fUL) == EVIOCGABS(0)) {
        struct input_absinfo *ai = arg;
        int code = _IOC_NR(req) & 0x3f;
        memset(ai, 0, sizeof(*ai));
        if (code == ABS_HAT0X || code == ABS_HAT0Y) { ai->minimum = -1; ai->maximum = 1; return 0; }
        ai->minimum = -32768; ai->maximum = 32767; ai->resolution = 1;
        return 0;
    }
    errno = ENOTTY; return -1;
}
