/*
  Tiny synthetic evdev device via /dev/uinput, for tests and latency
  benchmarks. Not part of the library.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "uinput_synth.h"
#include "input_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <pthread.h>
#include <poll.h>
#include <limits.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

struct UInputDevice
{
    int fd;
    /* An FF device has to answer the kernel's upload/erase callbacks or every
     * EVIOCSFF blocks until it times out. `ff_thread` is the thread that reads
     * those requests off the uinput fd and replies; it is joined by
     * uinput_synth_destroy. */
    pthread_t ff_thread;
    bool ff_thread_running;
    volatile bool ff_thread_stop;
};

/* Service the kernel's force-feedback callbacks.
 *
 * With ff_effects_max set, uinput does not emulate FF: it forwards every
 * upload through an EV_UINPUT event and *blocks* the caller's ioctl until
 * userspace answers with UI_BEGIN_FF_UPLOAD/UI_END_FF_UPLOAD. Without this
 * loop a perfectly correct EVIOCSFF in the code under test sits there until
 * the kernel times it out with ETIMEDOUT, which looks exactly like a bug in
 * the caller. That is the trap this thread exists to avoid.
 *
 * See linux/uinput.h "To write a force-feedback-capable driver". */
static void *ff_callback_thread(void *arg)
{
    UInputDevice *dev = (UInputDevice *)arg;
    struct pollfd pfd;

    pfd.fd = dev->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    while (!dev->ff_thread_stop) {
        struct input_event ev;
        int ready = poll(&pfd, 1, 50);

        if (ready <= 0) {
            continue;
        }
        if (read(dev->fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) {
            continue;
        }
        if (ev.type != EV_UINPUT) {
            continue;
        }
        if (ev.code == UI_FF_UPLOAD) {
            struct uinput_ff_upload upload;
            memset(&upload, 0, sizeof(upload));
            upload.request_id = (uint32_t)ev.value;
            /* Reading it back is enough: the effect came from the caller and
             * the return code 0 tells the kernel it was applied. */
            (void)ioctl(dev->fd, UI_BEGIN_FF_UPLOAD, &upload);
            upload.retval = 0;
            (void)ioctl(dev->fd, UI_END_FF_UPLOAD, &upload);
        } else if (ev.code == UI_FF_ERASE) {
            struct uinput_ff_erase erase;
            memset(&erase, 0, sizeof(erase));
            erase.request_id = (uint32_t)ev.value;
            (void)ioctl(dev->fd, UI_BEGIN_FF_ERASE, &erase);
            erase.retval = 0;
            (void)ioctl(dev->fd, UI_END_FF_ERASE, &erase);
        }
    }
    return NULL;
}

/* Without udev, the kernel creates /dev/input/eventN as root-only, so a test
 * that is not running as root cannot open it. When this process *is* root
 * (the tests are run through sudo in CI-like sandboxes), open up the node that
 * was just created so the device is reachable either way. Best-effort: a
 * failure here is not an error, it only means the node stays root-only.
 *
 * `before` is a snapshot of which event nodes existed; only newer ones are
 * touched, so an unrelated real device is never made world-readable. */
static void open_up_new_event_nodes(int before)
{
    DIR *dir;
    char path[PATH_MAX];
    struct dirent *entry;
    struct stat st;

    if (before < 0) {
        return; /* snapshot not available; leave permissions alone */
    }
    dir = opendir("/dev/input");
    if (!dir) {
        return;
    }
    while ((entry = readdir(dir)) != NULL) {
        int index;
        if (strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }
        index = atoi(entry->d_name + 5);
        if (index < before) {
            continue;
        }
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        if (stat(path, &st) == 0 && S_ISCHR(st.st_mode)) {
            (void)chmod(path, 0666);
        }
    }
    closedir(dir);
}

/* How many /dev/input/eventN nodes exist right now, or -1 if unreadable. */
static int count_event_nodes(void)
{
    DIR *dir = opendir("/dev/input");
    int count = 0;
    struct dirent *entry;

    if (!dir) {
        return -1;
    }
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "event", 5) == 0) {
            count++;
        }
    }
    closedir(dir);
    return count;
}

UInputDevice *uinput_synth_create(const char *name)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        fd = open("/dev/input/uinput", O_WRONLY | O_NONBLOCK);
    }
    if (fd < 0) {
        return NULL;
    }

    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_REL) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0) {
        close(fd);
        return NULL;
    }
    /* a few keys + mouse axes/buttons */
    uint16_t keys[] = { KEY_ESC, KEY_W, KEY_A, KEY_S, KEY_D, KEY_Q, KEY_ENTER, KEY_SPACE };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (ioctl(fd, UI_SET_KEYBIT, keys[i]) < 0) {
            close(fd);
            return NULL;
        }
    }
    uint16_t btns[] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
    for (size_t i = 0; i < sizeof(btns) / sizeof(btns[0]); i++) {
        if (ioctl(fd, UI_SET_KEYBIT, btns[i]) < 0) {
            close(fd);
            return NULL;
        }
    }
    uint16_t rels[] = { REL_X, REL_Y, REL_WHEEL, REL_HWHEEL };
    for (size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
        if (ioctl(fd, UI_SET_RELBIT, rels[i]) < 0) {
            close(fd);
            return NULL;
        }
    }

    struct uinput_setup setup;
    memset(&setup, 0, sizeof(setup));
    snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "%s", name ? name : "sdlop-synth");
    setup.id.bustype = BUS_USB;
    setup.id.vendor = 0x1234;
    setup.id.product = 0x5678;

    const int nodes_before = count_event_nodes();
    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return NULL;
    }

    UInputDevice *dev = calloc(1, sizeof(*dev));
    if (!dev) {
        ioctl(fd, UI_DEV_DESTROY);
        close(fd);
        return NULL;
    }
    dev->fd = fd;
    /* give udev/the kernel a moment to create /dev/input/eventN */
    usleep(200 * 1000);
    open_up_new_event_nodes(nodes_before);
    return dev;
}

UInputDevice *uinput_synth_create_joystick(const char *name,
                                           const uint16_t *axes, int num_axes,
                                           const uint16_t *buttons, int num_buttons)
{
    return uinput_synth_create_joystick_props(name, axes, num_axes, buttons, num_buttons, false);
}

UInputDevice *uinput_synth_create_joystick_props(const char *name,
                                                 const uint16_t *axes, int num_axes,
                                                 const uint16_t *buttons, int num_buttons,
                                                 bool accelerometer)
{
    return uinput_synth_create_joystick_res(name, axes, num_axes, buttons, num_buttons,
                                            accelerometer, 0);
}

/* absinfo.resolution for the next uinput_synth_create_joystick_full() call.
 * It cannot be set afterwards: UI_ABS_SETUP only applies before UI_DEV_CREATE,
 * and a live device ignores or rejects it. 0 keeps the old behaviour, which is
 * what most of these fixtures want (a node that does not report a resolution).
 * A real sensor node does report one -- hid-playstation calls
 * input_abs_set_res(sensor, ABS_X, DS_ACC_RES_PER_G) -- so a test that only
 * ever sees 0 is not exercising the path a real pad takes. */
static int32_t synth_axis_resolution;

UInputDevice *uinput_synth_create_joystick_res(const char *name,
                                               const uint16_t *axes, int num_axes,
                                               const uint16_t *buttons, int num_buttons,
                                               bool accelerometer, int32_t resolution)
{
    UInputDevice *dev;

    synth_axis_resolution = resolution;
    dev = uinput_synth_create_joystick_full(name, axes, num_axes, buttons,
                                            num_buttons, accelerometer, false, false);
    synth_axis_resolution = 0;
    return dev;
}

UInputDevice *uinput_synth_create_joystick_full(const char *name,
                                                const uint16_t *axes, int num_axes,
                                                const uint16_t *buttons, int num_buttons,
                                                bool accelerometer, bool ff_rumble,
                                                bool ff_sine)
{
    /* O_RDWR, not O_WRONLY: an FF device receives the kernel's upload/erase
     * requests as EV_UINPUT events *on this descriptor*. With write-only the
     * read() fails with EBADF, the request is never answered, and the caller's
     * EVIOCSFF blocks until the kernel times it out. */
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        fd = open("/dev/input/uinput", O_RDWR | O_NONBLOCK);
    }
    if (fd < 0) {
        return NULL;
    }

    if (ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0) {
        close(fd);
        return NULL;
    }
    for (int i = 0; i < num_axes; i++) {
        struct uinput_abs_setup abs;
        memset(&abs, 0, sizeof(abs));
        abs.code = axes[i];
        abs.absinfo.minimum = -32768;
        abs.absinfo.maximum = 32767;
        abs.absinfo.resolution = synth_axis_resolution;
        if (ioctl(fd, UI_SET_ABSBIT, axes[i]) < 0 ||
            ioctl(fd, UI_ABS_SETUP, &abs) < 0) {
            close(fd);
            return NULL;
        }
    }
    for (int i = 0; i < num_buttons; i++) {
        if (ioctl(fd, UI_SET_KEYBIT, buttons[i]) < 0) {
            close(fd);
            return NULL;
        }
    }

    if (ff_rumble || ff_sine) {
        /* The kernel refuses UI_DEV_CREATE with "ff_effects_max should be
         * non-zero when FF_BIT is set" (uinput_create_device), and
         * ff_effects_max only exists in the legacy struct uinput_user_dev
         * write path, not in struct uinput_setup. FF_GAIN and one waveform are
         * also required for the device to be accepted at all. So an FF device
         * announces itself the old way. */
        if (ioctl(fd, UI_SET_EVBIT, EV_FF) < 0 ||
            ioctl(fd, UI_SET_FFBIT, FF_GAIN) < 0 ||
            ioctl(fd, UI_SET_FFBIT, FF_PERIODIC) < 0 ||
            ioctl(fd, UI_SET_FFBIT, FF_SINE) < 0) {
            close(fd);
            return NULL;
        }
        if (ff_rumble && ioctl(fd, UI_SET_FFBIT, FF_RUMBLE) < 0) {
            close(fd);
            return NULL;
        }
        {
            struct uinput_user_dev legacy;

            memset(&legacy, 0, sizeof(legacy));
            snprintf(legacy.name, sizeof(legacy.name), "%s", name ? name : "sdlop-ff");
            legacy.id.bustype = BUS_USB;
            legacy.id.vendor = 0x1234;
            legacy.id.product = 0x5678;
            legacy.id.version = 0x0100;
            legacy.ff_effects_max = 16;
            /* UI_ABS_SETUP only takes effect through the modern
             * UI_DEV_SETUP announcement, and an FF device cannot use that
             * (ff_effects_max has no field there). Without this the axes come
             * back from EVIOCGABS with min == max == 0 and every caller
             * correctly rejects the device as unusable. */
            for (int i = 0; i < num_axes; ++i) {
                legacy.absmin[axes[i]] = -32768;
                legacy.absmax[axes[i]] = 32767;
            }
            if (write(fd, &legacy, sizeof(legacy)) != (ssize_t)sizeof(legacy)) {
                close(fd);
                return NULL;
            }
        }
    }

    if (accelerometer) {
        /* UI_SET_PROPBIT is a no-op on some kernels, so this is best-effort;
         * a call that fails here simply means the device is not tagged. */
        (void)ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_ACCELEROMETER);
    }

    struct uinput_setup setup;
    memset(&setup, 0, sizeof(setup));
    snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "%s", name ? name : "sdlop-joystick");
    setup.id.bustype = BUS_USB;
    setup.id.vendor = 0x1234;
    setup.id.product = 0x5678;
    setup.id.version = 0x0100;
    /* An FF device was already announced through the legacy write and must not
     * go through UI_DEV_SETUP as well. */
    const bool announced_legacy = (ff_rumble || ff_sine);
    const int nodes_before = count_event_nodes();
    if ((!announced_legacy && ioctl(fd, UI_DEV_SETUP, &setup) < 0) ||
        ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return NULL;
    }

    UInputDevice *dev = calloc(1, sizeof(*dev));
    if (!dev) {
        ioctl(fd, UI_DEV_DESTROY);
        close(fd);
        return NULL;
    }
    dev->fd = fd;
    if (announced_legacy) {
        /* Answer the kernel's FF callbacks; without this any EVIOCSFF from the
         * code under test blocks until the kernel gives up. */
        dev->ff_thread_stop = false;
        if (pthread_create(&dev->ff_thread, NULL, ff_callback_thread, dev) == 0) {
            dev->ff_thread_running = true;
        }
    }
    usleep(200 * 1000);
    open_up_new_event_nodes(nodes_before);
    return dev;
}

UInputDevice *uinput_synth_create_sensor(const char *name, bool gyro)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        fd = open("/dev/input/uinput", O_WRONLY | O_NONBLOCK);
    }
    if (fd < 0) {
        return NULL;
    }

    if (ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0) {
        close(fd);
        return NULL;
    }
    /* A gyro exposes only ABS_RX/RY/RZ: the worker's accel fallback also
     * matches ABS_X/Y/Z, which would misclassify a device carrying both
     * ranges as an accelerometer. */
    uint16_t axes[] = { ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ };
    const int base = gyro ? 3 : 0;
    for (int i = base; i < base + 3; i++) {
        struct uinput_abs_setup abs;
        memset(&abs, 0, sizeof(abs));
        abs.code = axes[i];
        abs.absinfo.minimum = -32768;
        abs.absinfo.maximum = 32767;
        if (ioctl(fd, UI_SET_ABSBIT, axes[i]) < 0 ||
            ioctl(fd, UI_ABS_SETUP, &abs) < 0) {
            close(fd);
            return NULL;
        }
    }
    if (!gyro && ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_ACCELEROMETER) < 0) {
        /* not fatal: the ABS_X/Y/Z fallback classification still applies */
    }
    /* A gyro must NOT advertise INPUT_PROP_ACCELEROMETER: the worker checks
     * that property first and would classify it as an accelerometer. */

    struct uinput_setup setup;
    memset(&setup, 0, sizeof(setup));
    snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "%s", name ? name : "sdlop-sensor");
    setup.id.bustype = BUS_USB;
    setup.id.vendor = 0x1234;
    setup.id.product = gyro ? 0x5679 : 0x5678;
    setup.id.version = 0x0100;
    const int nodes_before = count_event_nodes();
    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return NULL;
    }

    UInputDevice *dev = calloc(1, sizeof(*dev));
    if (!dev) {
        ioctl(fd, UI_DEV_DESTROY);
        close(fd);
        return NULL;
    }
    dev->fd = fd;
    usleep(200 * 1000);
    open_up_new_event_nodes(nodes_before);
    return dev;
}

/* Can this kernel actually emulate force feedback through uinput?
 *
 * Not every one can. This sandbox's input stack answers UI_GET_VERSION with 0
 * and rejects EVIOCSFF/EVIOCGEFFECTS even for a minimal, hand-built FF device,
 * so an effect can never be uploaded there no matter what the code under test
 * does. A test that reported "rumble failed" in that situation would be
 * blaming the library for the environment. */
bool uinput_synth_ff_supported(void)
{
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK);
    unsigned int version = 0;
    int effects = 0;
    bool ok;

    if (fd < 0) {
        fd = open("/dev/input/uinput", O_RDWR | O_NONBLOCK);
    }
    if (fd < 0) {
        return false;
    }
    ok = (ioctl(fd, UI_GET_VERSION, &version) == 0) && version > 0;
    if (ok) {
        /* A device that announces FF has to exist before the ioctl answers. */
        ok = (ioctl(fd, UI_SET_EVBIT, EV_FF) == 0) &&
             (ioctl(fd, UI_SET_FFBIT, FF_GAIN) == 0) &&
             (ioctl(fd, UI_SET_FFBIT, FF_RUMBLE) == 0);
    }
    if (ok) {
        struct uinput_user_dev legacy;

        memset(&legacy, 0, sizeof(legacy));
        snprintf(legacy.name, sizeof(legacy.name), "sdlop-ff-probe");
        legacy.id.bustype = BUS_USB;
        legacy.ff_effects_max = 4;
        ok = write(fd, &legacy, sizeof(legacy)) == (ssize_t)sizeof(legacy) &&
             ioctl(fd, UI_DEV_CREATE) == 0;
    }
    if (ok) {
        ok = ioctl(fd, EVIOCGEFFECTS, &effects) == 0 && effects > 0;
        ioctl(fd, UI_DEV_DESTROY);
    }
    close(fd);
    return ok;
}

void uinput_synth_destroy(UInputDevice *dev)
{
    if (!dev) {
        return;
    }
    if (dev->ff_thread_running) {
        dev->ff_thread_stop = true;
        pthread_join(dev->ff_thread, NULL);
        dev->ff_thread_running = false;
    }
    ioctl(dev->fd, UI_DEV_DESTROY);
    close(dev->fd);
    free(dev);
}

static bool emit(UInputDevice *dev, uint16_t type, uint16_t code, int32_t value)
{
    if (!dev) {
        errno = EINVAL;
        return false;
    }
    struct input_event ie;
    memset(&ie, 0, sizeof(ie));
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) {
        return false;
    }
    ie.input_event_sec = ts.tv_sec;
    ie.input_event_usec = (suseconds_t)(ts.tv_nsec / 1000);
    ie.type = type;
    ie.code = code;
    ie.value = value;
    return input_write_record(dev->fd, &ie, sizeof(ie));
}

bool uinput_synth_key(UInputDevice *dev, uint16_t code, int32_t value)
{
    return emit(dev, EV_KEY, code, value);
}

bool uinput_synth_abs(UInputDevice *dev, uint16_t code, int32_t value)
{
    return emit(dev, EV_ABS, code, value);
}

bool uinput_synth_rel(UInputDevice *dev, uint16_t code, int32_t value)
{
    return emit(dev, EV_REL, code, value);
}

bool uinput_synth_syn(UInputDevice *dev)
{
    return emit(dev, EV_SYN, SYN_REPORT, 0);
}
