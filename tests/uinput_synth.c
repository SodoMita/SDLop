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
};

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
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        fd = open("/dev/input/uinput", O_WRONLY | O_NONBLOCK);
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

void uinput_synth_destroy(UInputDevice *dev)
{
    if (!dev) {
        return;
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
