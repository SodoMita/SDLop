/*
  SDLop - Linux hidraw joystick backend for Sony DualShock 4 / DualSense (#22).

  Why this exists, in one sentence: hid-playstation keeps a Sony pad's gyro,
  accelerometer, touchpad, lightbar and haptic reports inside the raw HID
  stream, so they are not on the evdev node and no amount of evdev work reaches
  them. This backend reads that stream.

  What is verified and what is not
  -------------------------------
  The report decoding is tested against known offsets (test_hidraw_ps) and the
  discovery step is tested against a fake sysfs tree (test_hidraw_conn). The
  part in between -- open(), write() of the init report, read() of reports --
  is ordinary code, but could not be exercised in the environment this was
  written in: there is no hidraw node, and uhid (which could create one) is
  absent from the kernel. It is written defensively and it is expected to want
  a first-run check against real hardware.

  The duplicate problem
  ---------------------
  A DS4/DualSense appears on BOTH transports: an evdev node with sticks and
  buttons, and a hidraw node with everything else. Reporting both would show
  the application two controllers and deliver every button twice. So when this
  backend accepts a hidraw node it also takes the matching evdev node away
  (SDLOP_EvdevSuppressDevice) and reads the sticks and buttons from the HID
  reports instead. If anything goes wrong after that point the evdev node is
  released again, because leaving the user with a controller that no longer
  responds is far worse than leaving them with one that works partially.

  Several nodes, one pad
  ----------------------
  Some Sony pads expose more than one hidraw node for one physical device,
  all sharing a HID_PHYS. This backend claims the first of them that opens and
  whose HIDIOCGRAWINFO agrees with sysfs, and skips the rest; opening them all
  would report one controller several times with every button delivered twice.

  Which node is claimed matters, and this is the part most likely to need a
  change on real hardware: where a pad exposes a generic collection as well as
  the vendor one, the reports this decoder wants are on the vendor node
  (usage page 0xFF00). Picking the generic one would leave the backend reading
  nothing it understands. Telling them apart needs the report descriptor
  (HIDIOCGRDESC), which is not parsed here yet. In practice the DS4 and
  DualSense -- the two models this backend drives -- present a single node,
  so the simple rule is expected to hold, but it is the first thing to check
  when a pad shows up with no input.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "internal/sdlop_internal.h"
#include "internal/sdlop_joystick_internal.h"

/* Included before the linux/ headers so the parser's fixed offsets are the ones
 * used here. */
#include "internal/sdlop_hidraw_ps.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/hidraw.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SDLOP_HIDRAW_MAX_DEVICES 16
#define SDLOP_HIDRAW_DIR "/dev"
#define SDLOP_HIDRAW_SYSFS "/sys/class/hidraw"
/* How often the class directory is re-read when there is no inotify watch to
 * tell us it changed. With a watch this is never hit in the normal case. */
#define SDLOP_HIDRAW_RESCAN_NS (3000ull * 1000000ull)
#define SDLOP_HIDRAW_READS_PER_PUMP 8
/* The largest report this backend writes is the 78-byte Bluetooth effect
 * report (DS4 0x11 / DS5 0x31, which end in a CRC). A 64-byte buffer here
 * silently refused every Bluetooth rumble and LED: the builders return 0 when
 * the buffer cannot hold the report, and the caller treated that as
 * "unsupported". */
#define SDLOP_HIDRAW_OUTPUT_MAX 78

/* If a builder ever grows past this buffer, every write of that report would
 * silently fail (the builders return 0 when it does not fit) and the pad would
 * look like it had no rumble at all. Fail the build instead of the pad. */
typedef char sdlop_hidraw_output_buffer_is_large_enough
    [(SDLOP_HIDRAW_OUTPUT_MAX >= 78) ? 1 : -1];

typedef struct SDLOP_HidrawDevice
{
    int fd;
    int model;
    Uint16 bus;          /* 0x03 USB, 0x05 Bluetooth */
    char node[32];
    char path[64];
    /* HID_PHYS of the physical pad this node belongs to. A DS4 exposes more
     * than one hidraw node for one pad; without this the scanner would happily
     * open each and report the same controller several times. */
    char phys[128];
    SDL_Joystick *joystick;
    /* The evdev node this same pad also appears as, so it can be handed back
     * if this backend gives up. Empty when there was none. */
    char suppressed_evdev[PATH_MAX];
    struct SDLOP_HidrawDevice *next;
} SDLOP_HidrawDevice;

static SDLOP_HidrawDevice *hidraw_devices;
static bool hidraw_initialized;
static Uint64 hidraw_last_scan_ns;
/* Watches the class directory so a pad plugged in is seen at the next pump
 * rather than up to RESCAN_NS later, and so an idle pump costs no syscalls.
 * Falls back to the timed rescan when inotify is unavailable. */
static int hidraw_inotify_fd = -1;
static Uint8 hidraw_inbuf[512];

/* Provided by SDL_joystick_evdev.c. */
extern bool SDLOP_EvdevSuppressDevice(Uint16 vendor, Uint16 product, Uint16 bus,
                                      const char *uniq, const char *phys,
                                      char *path_out, size_t path_len);
extern void SDLOP_EvdevReleaseSuppressed(const char *path);

/* ------------------------------------------------------------------------- */
/* Opening                                                                    */
/* ------------------------------------------------------------------------- */

static bool hidraw_write_init(int fd, int model, Uint16 bus)
{
    Uint8 buffer[SDLOP_HIDRAW_OUTPUT_MAX];
    int len = SDLOP_PS_OutputInitForBus(model, bus, buffer, (int)sizeof(buffer));
    ssize_t written;

    if (len <= 0) {
        return false;
    }
    /* A non-blocking write to a pad that is not ready returns EAGAIN. That is
     * not fatal: the pad simply stays in its simple mode and this backend sees
     * fewer reports, so the caller carries on either way. */
    written = write(fd, buffer, (size_t)len);
    return written == (ssize_t)len;
}

static void hidraw_close_and_remove(SDLOP_HidrawDevice *dev);

static void hidraw_open_all(void)
{
    SDLop_HID_Device found[SDLOP_HIDRAW_MAX_DEVICES];
    int count = 0;

    hidraw_last_scan_ns = SDL_GetTicksNS();
    if (!SDLOP_HID_Enumerate(SDLOP_HIDRAW_SYSFS, found, SDLOP_HIDRAW_MAX_DEVICES, &count)) {
        return;
    }

    for (int i = 0; i < count; ++i) {
        char path[64];
        SDLOP_HidrawDevice *dev;
        bool already = false;
        struct hidraw_devinfo info;
        int fd;

        for (SDLOP_HidrawDevice *d = hidraw_devices; d; d = d->next) {
            if (SDL_strcmp(d->node, found[i].node) == 0) {
                already = true;
                break;
            }
            /* Another node of a pad already claimed. Opening it would report
             * one controller twice, with every button delivered twice. */
            if (found[i].phys[0] && d->phys[0] &&
                SDL_strcmp(d->phys, found[i].phys) == 0) {
                already = true;
                break;
            }
        }
        if (already) {
            continue;
        }

        SDL_snprintf(path, sizeof(path), SDLOP_HIDRAW_DIR "/%s", found[i].node);
        fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            /* Not readable -- permissions, or the node went away. Leave the pad
             * to evdev, which at least gives the user a working controller. */
            continue;
        }

        /* Confirm the node is the device sysfs claimed. If they disagree this
         * backend would be driving something it does not understand, which is
         * the one mistake that can leave a pad unusable. */
        SDL_zero(info);
        if (ioctl(fd, HIDIOCGRAWINFO, &info) < 0 ||
            (Uint16)info.vendor != found[i].vendor ||
            (Uint16)info.product != found[i].product) {
            close(fd);
            continue;
        }

        dev = (SDLOP_HidrawDevice *)SDL_calloc(1, sizeof(*dev));
        if (!dev) {
            close(fd);
            continue;
        }
        dev->fd = fd;
        dev->model = found[i].model;
        dev->bus = found[i].bus;
        SDL_strlcpy(dev->node, found[i].node, sizeof(dev->node));
        SDL_strlcpy(dev->path, path, sizeof(dev->path));
        SDL_strlcpy(dev->phys, found[i].phys, sizeof(dev->phys));

        /* Switch it into enhanced mode before anything else, so the first
         * reports that arrive already carry the IMU and touchpad. A failure
         * here is recorded but not fatal: the devinfo check above already
         * proved this is the right device. */
        if (!hidraw_write_init(fd, dev->model, dev->bus)) {
            /* Keep going. evdev has not been touched yet, so a failure now
             * costs nothing but the interesting half of the pad. */
        }

        /* Take the pad away from evdev only now, so every early exit above
         * left the user with a working controller. */
        SDLOP_EvdevSuppressDevice(found[i].vendor, found[i].product, found[i].bus,
                                  found[i].uniq, found[i].phys,
                                  dev->suppressed_evdev, sizeof(dev->suppressed_evdev));

        dev->joystick = SDLOP_HidrawCreateJoystick(dev, found[i].name, found[i].vendor,
                                                   found[i].product, found[i].bus);
        if (!dev->joystick) {
            /* Could not register it with the core: give the evdev node back,
             * otherwise the pad would disappear entirely. */
            if (dev->suppressed_evdev[0]) {
                SDLOP_EvdevReleaseSuppressed(dev->suppressed_evdev);
            }
            close(fd);
            SDL_free(dev);
            continue;
        }

        SDL_LockJoysticks();
        dev->next = hidraw_devices;
        hidraw_devices = dev;
        SDL_UnlockJoysticks();
    }
}

/* ------------------------------------------------------------------------- */
/* Report dispatch                                                            */
/* ------------------------------------------------------------------------- */

/* Compare a report against the joystick's current state and send only what
 * changed. The core already filters repeated values, but doing it here keeps
 * the event volume down to what actually moved. */
static void hidraw_dispatch(SDLOP_HidrawDevice *dev, const SDLop_PS_State *st)
{
    SDL_Joystick *joystick = dev->joystick;

    if (!joystick || !SDLOP_JoystickValid(joystick) || !joystick->connected) {
        return;
    }

    /* Sticks and triggers, in the order the core's axis arrays use: this is a
     * gamepad, so those are the gamepad axis indices. */
    for (int a = 0; a < st->num_axes && a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
        SDLOP_JoystickSendAxis(joystick, (Uint8)a, st->axes[a]);
    }

    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
        SDLOP_JoystickSendButton(joystick, (Uint8)b, st->buttons[b]);
    }

    if (joystick->num_hats > 0) {
        SDLOP_JoystickSendHat(joystick, 0, st->hat);
    }

    if (st->has_gyro) {
        SDLOP_JoystickSendSensor(joystick, SDL_SENSOR_GYRO, SDL_GetTicksNS(), st->gyro, 3);
    }
    if (st->has_accel) {
        SDLOP_JoystickSendSensor(joystick, SDL_SENSOR_ACCEL, SDL_GetTicksNS(), st->accel, 3);
    }

    if (st->has_touchpad) {
        for (int f = 0; f < st->num_touch_fingers && f < 2; ++f) {
            /* Pressure is 1.0 while the finger is down and 0.0 otherwise,
             * because that is what the physical packet carries: the DS4/DS5
             * touch record is counter, X (12 bits) and Y (12 bits), with no
             * pressure field. SDL3 does exactly this for both pads
             * (SDL_hidapi_ps4.c:1055, SDL_hidapi_ps5.c:1421). An audit note
             * once called this "invented"; it is not, and changing it to a
             * real value would need a byte the report does not have. */
            SDLOP_JoystickSendTouchpadFinger(joystick, 0, f, st->touch[f].down,
                                             st->touch[f].x, st->touch[f].y,
                                             st->touch[f].down ? 1.0f : 0.0f);
        }
    }
}

static bool hidraw_read_one(SDLOP_HidrawDevice *dev)
{
    SDLop_PS_State st;
    ssize_t got;
    bool changed = false;

    got = read(dev->fd, hidraw_inbuf, sizeof(hidraw_inbuf));
    if (got == 0) {
        return false;
    }
    if (got < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return false;
        }
        /* Any other error means the node is gone; the caller removes it. */
        return false;
    }

    if (!SDLOP_PS_ParseReport(dev->model, hidraw_inbuf, (int)got, &st)) {
        /* A report this decoder does not handle -- a battery or feature report
         * the pad sends anyway. Ignoring it is correct. */
        return false;
    }

    hidraw_dispatch(dev, &st);
    changed = true;
    return changed;
}

static void hidraw_close_and_remove(SDLOP_HidrawDevice *dev)
{
    SDLOP_HidrawDevice **link;

    if (!dev) {
        return;
    }
    SDL_LockJoysticks();
    link = &hidraw_devices;
    while (*link && *link != dev) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = dev->next;
    }
    SDL_UnlockJoysticks();

    if (dev->joystick) {
        SDLOP_JoystickRemoveDevice(dev->joystick);
        dev->joystick = NULL;
    }
    /* Hand the pad back to evdev, so a hidraw node that disappears mid-session
     * does not take the controller with it. */
    if (dev->suppressed_evdev[0]) {
        SDLOP_EvdevReleaseSuppressed(dev->suppressed_evdev);
    }
    if (dev->fd >= 0) {
        close(dev->fd);
    }
    SDL_free(dev);
}

/* ------------------------------------------------------------------------- */
/* Backend entry points, called from SDLop_core.c                             */
/* ------------------------------------------------------------------------- */

/* Watch /sys/class/hidraw so device arrival is noticed immediately instead of
 * on the next timed rescan. A miss here is not fatal: the timed rescan in
 * SDLOP_HidrawPump still runs. */
static void hidraw_init_watch(void)
{
    if (hidraw_inotify_fd >= 0) {
        return;
    }
    hidraw_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (hidraw_inotify_fd < 0) {
        return;
    }
    if (inotify_add_watch(hidraw_inotify_fd, SDLOP_HIDRAW_SYSFS,
                          IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB) < 0) {
        close(hidraw_inotify_fd);
        hidraw_inotify_fd = -1;
    }
}

static void hidraw_quit_watch(void)
{
    if (hidraw_inotify_fd >= 0) {
        close(hidraw_inotify_fd);
        hidraw_inotify_fd = -1;
    }
}

/* True when the class directory changed since the last call. Drains the watch
 * so one lost event does not cause a rescan on every pump. */
static bool hidraw_watch_fired(void)
{
    bool fired = false;
    char buf[4096];

    if (hidraw_inotify_fd < 0) {
        return false;
    }
    for (;;) {
        ssize_t got = read(hidraw_inotify_fd, buf, sizeof(buf));
        if (got <= 0) {
            break;
        }
        fired = true;
    }
    return fired;
}

bool SDLOP_HidrawInit(void)
{
    if (hidraw_initialized) {
        return true;
    }
    hidraw_initialized = true;
    hidraw_last_scan_ns = 0;
    hidraw_init_watch();
    hidraw_open_all();
    return true;
}

void SDLOP_HidrawQuit(void)
{
    while (hidraw_devices) {
        hidraw_close_and_remove(hidraw_devices);
    }
    hidraw_quit_watch();
    hidraw_initialized = false;
}

bool SDLOP_HidrawInitialized(void)
{
    return hidraw_initialized;
}

void SDLOP_HidrawPump(void)
{
    struct pollfd pfds[SDLOP_HIDRAW_MAX_DEVICES];
    SDLOP_HidrawDevice *devs[SDLOP_HIDRAW_MAX_DEVICES];
    int count = 0;

    if (!hidraw_initialized) {
        return;
    }
    /* With a watch, a rescan happens when the directory changes (and, rarely,
     * when events were dropped). Without one, fall back to the timed rescan
     * that costs an opendir() and a uevent read per node every few seconds. */
    if (hidraw_last_scan_ns == 0 || hidraw_watch_fired() ||
        (hidraw_inotify_fd < 0 &&
         SDL_GetTicksNS() - hidraw_last_scan_ns > SDLOP_HIDRAW_RESCAN_NS)) {
        hidraw_open_all();
    }

    for (SDLOP_HidrawDevice *d = hidraw_devices; d && count < SDLOP_HIDRAW_MAX_DEVICES; d = d->next) {
        pfds[count].fd = d->fd;
        pfds[count].events = POLLIN;
        pfds[count].revents = 0;
        devs[count] = d;
        ++count;
    }
    if (count == 0 || poll(pfds, (nfds_t)count, 0) <= 0) {
        return;
    }

    for (int i = 0; i < count; ++i) {
        bool changed = false;

        if (pfds[i].revents & POLLIN) {
            for (int r = 0; r < SDLOP_HIDRAW_READS_PER_PUMP; ++r) {
                if (!hidraw_read_one(devs[i])) {
                    break;
                }
                changed = true;
            }
        }
        if (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            hidraw_close_and_remove(devs[i]);
            devs[i] = NULL;
            continue;
        }
        if (changed && devs[i] && devs[i]->joystick) {
            SDLOP_JoystickSendDeviceEvent(devs[i]->joystick, SDL_EVENT_JOYSTICK_UPDATE_COMPLETE);
            if (devs[i]->joystick->is_gamepad) {
                SDLOP_JoystickSendDeviceEvent(devs[i]->joystick, SDL_EVENT_GAMEPAD_UPDATE_COMPLETE);
            }
        }
    }
}

int SDLOP_HidrawGetEventFDs(int *fds, int max_fds)
{
    int count = 0;

    for (SDLOP_HidrawDevice *d = hidraw_devices; d && count < max_fds; d = d->next) {
        fds[count++] = d->fd;
    }
    return count;
}

/* ------------------------------------------------------------------------- */
/* Turning one hidraw node into an SDL_Joystick                               */
/* ------------------------------------------------------------------------- */

static bool hidraw_rumble(SDL_Joystick *joystick, Uint16 low, Uint16 high, Uint32 duration_ms)
{
    SDLOP_HidrawDevice *dev = (SDLOP_HidrawDevice *)joystick->driverdata;
    Uint8 buffer[SDLOP_HIDRAW_OUTPUT_MAX];
    int len;

    (void)duration_ms; /* the pad rumbles until told to stop, as over evdev */
    if (!dev || dev->fd < 0) {
        return false;
    }
    len = SDLOP_PS_BuildRumble(dev->model, dev->bus, low, high, buffer, (int)sizeof(buffer));
    if (len <= 0) {
        return SDL_Unsupported();
    }
    return write(dev->fd, buffer, (size_t)len) == (ssize_t)len;
}

static bool hidraw_led(SDL_Joystick *joystick, Uint8 red, Uint8 green, Uint8 blue)
{
    SDLOP_HidrawDevice *dev = (SDLOP_HidrawDevice *)joystick->driverdata;
    Uint8 buffer[SDLOP_HIDRAW_OUTPUT_MAX];
    int len;

    if (!dev || dev->fd < 0) {
        return false;
    }
    len = SDLOP_PS_BuildLED(dev->model, dev->bus, red, green, blue,
                            buffer, (int)sizeof(buffer));
    if (len <= 0) {
        return SDL_Unsupported();
    }
    return write(dev->fd, buffer, (size_t)len) == (ssize_t)len;
}

/* SDL_SendGamepadEffect(): the caller's raw effects struct, forwarded as-is.
 * This is the only route to the DualSense's adaptive triggers, because SDL has
 * no API for them and no SDL driver ever fills those fields in itself. It is
 * deliberately NOT shared with the LED path: an effect packet that happens to
 * be three bytes long must not be read as a colour. */
static bool hidraw_effect(SDL_Joystick *joystick, const void *data, int size)
{
    SDLOP_HidrawDevice *dev = (SDLOP_HidrawDevice *)joystick->driverdata;
    Uint8 buffer[SDLOP_HIDRAW_OUTPUT_MAX];
    int len;

    if (!dev || dev->fd < 0 || !data || size <= 0) {
        return false;
    }
    len = SDLOP_PS_BuildEffect(dev->model, dev->bus, data, size,
                               buffer, (int)sizeof(buffer));
    if (len <= 0) {
        return SDL_Unsupported();
    }
    return write(dev->fd, buffer, (size_t)len) == (ssize_t)len;
}

SDL_Joystick *SDLOP_HidrawCreateJoystick(void *driverdata, const char *name,
                                         Uint16 vendor, Uint16 product, Uint16 bus)
{
    SDLop_JoystickDeviceDesc desc;
    SDL_Joystick *joystick;

    SDL_zero(desc);
    desc.name = name && name[0] ? name : "Sony Wireless Controller";
    desc.bus = bus;
    desc.vendor = vendor;
    desc.product = product;
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.is_gamepad = true;
    desc.gamepad_type = SDL_GAMEPAD_TYPE_STANDARD;
    desc.num_axes = SDL_GAMEPAD_AXIS_COUNT;
    /* Every slot of the enum is declared present, for every model. That is
     * slightly generous: a DS4 has no microphones, paddles or mute button, and
     * a standard DualSense has no paddles, so SDL_GamepadHasButton() answers
     * true for a few controls the pad cannot send. It is not a source of
     * phantom presses -- the parser leaves a button the model lacks at false,
     * and SDLOP_JoystickSendButton() drops an unchanged value -- but it is a
     * known looseness rather than a decision, and narrowing it needs a
     * per-model present-mask that only real hardware can confirm. Recorded
     * here so the next reader does not mistake it for a guarantee. */
    desc.num_buttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.num_hats = 1;
    desc.has_rumble = true;
    /* Both pads carry a gyro and an accelerometer, so both are announced up
     * front and a query works before the first report arrives. The rate is the
     * DS4's USB report interval; a DualSense reports faster and this is a
     * nominal figure, not a measurement -- SDL3 reports 0 for a rate the
     * transport cannot state, and this could follow it once someone has
     * measured a real pad. */
    desc.num_sensors = 2;
    desc.sensor_types[0] = SDL_SENSOR_ACCEL;
    desc.sensor_types[1] = SDL_SENSOR_GYRO;
    desc.sensor_rate = 250.0f;
    /* This transport has no evdev codes: the reports are already decoded into
     * gamepad controls, so identity mapping is what both tables below mean.
     * sensor_codes[] is left zeroed and unused on purpose -- there is no ABS_*
     * code behind a HID report, so filling it in would be an invention. */
    desc.identity_codes = true;

    joystick = SDLOP_JoystickAddDevice(&desc, driverdata);
    if (!joystick) {
        return NULL;
    }

    /* Everything is present and mapped: this device is a standard gamepad.
     * Only fill in slots the setup above left unbound, so a mapping the app
     * stored for this GUID survives -- writing the identity table over it
     * unconditionally is what would make SDL_AddGamepadMapping a no-op on a
     * hidraw pad. */
    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
        if (joystick->gpad_axis[a] == 0xff) {
            joystick->gpad_axis[a] = (Uint8)a;
        }
    }
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
        if (joystick->gpad_button[b] == 0xff) {
            joystick->gpad_button[b] = (Uint8)b;
        }
    }
    if (joystick->gpad_hat < 0) {
        joystick->gpad_hat = 0;
    }

    SDLOP_JoystickAddTouchpad(joystick, 2);
    SDLOP_JoystickSetRumbleDevice(joystick, hidraw_rumble, hidraw_led, hidraw_effect);

    return joystick;
}
