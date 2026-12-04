/*
  SDLop - Linux evdev joystick backend.

  Enumerates /dev/input/event* through plain evdev ioctls (no libudev or
  libevdev dependency), reports connected devices to the public joystick /
  gamepad API and pumps axis, button and hat events from SDL_PumpEvents().

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "internal/sdlop_internal.h"
#include "internal/sdlop_joystick_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SDLOP_MAX_EVDEV_JOYSTICKS 64
#define SDLOP_MAX_NAME 128
#define SDLOP_MAX_AXES 16
#define SDLOP_MAX_BUTTONS 64
#define SDLOP_MAX_HATS 4
/* SDL3's fallback detection interval. Inotify normally makes this irrelevant;
 * it is a safety net for missed notifications. */
#define SDLOP_RESCAN_NS (3000ull * 1000000ull)

extern bool (*sdlop_joystick_rumble_impl)(SDL_Joystick *, Uint16, Uint16, Uint32);
extern bool (*sdlop_joystick_rumble_triggers_impl)(SDL_Joystick *, Uint16, Uint16, Uint32);

typedef struct SDLOP_EvdevJoystick
{
    int fd;
    char path[PATH_MAX];
    dev_t rdev;
    /* EVIOCGUNIQ (the pad's MAC on Bluetooth, empty on USB) and EVIOCGPHYS.
     * Two controllers of the same model share vendor, product and bus, so
     * those three alone cannot say which evdev node belongs to which physical
     * pad. These can. Empty when the kernel does not provide them. */
    char uniq[64];
    char phys[96];
    SDL_Joystick *joystick;
    int hat_raw[SDLOP_MAX_HATS][2];
    int hat_min[SDLOP_MAX_HATS][2];
    int hat_max[SDLOP_MAX_HATS][2];
    /* One frame of sensor axes, accumulated between SYN_REPORTs. Index 0 is
     * the accelerometer (ABS_X/Y/Z), 1 the gyroscope (ABS_RX/RY/RZ). */
    float sensor_value[2][3];
    bool sensor_pending[2];
    /* absinfo.resolution per sensor axis: converts a raw code to m/s^2 or
     * deg/s. Filled from the kernel at add time. */
    float sensor_res[2][3];
    /* Force feedback: kernel effect id (-1 until one is uploaded), plus the
     * last values so a "stop" can be recognised without an upload. */
    int ff_effect_id;
    Uint16 ff_low;
    Uint16 ff_high;
    struct SDLOP_EvdevJoystick *next;
} SDLOP_EvdevJoystick;

static SDLOP_EvdevJoystick *devices;
static bool initialized;
static Uint64 last_scan_ns;
static time_t last_input_dir_mtime;
static int inotify_fd = -1;

/* Pads the hidraw backend has taken over. A DS4/DualSense appears on both
 * transports, and reporting both would give the application two controllers
 * and doubled input, so the evdev node for a pad that hidraw accepted is
 * closed here and skipped by the scanner. Keyed by the node path, which is
 * what the hidraw backend gets back and what it hands to us again if it has
 * to give the pad up. */
/* Defined further down; the suppression helper calls it. */
static void remove_device(SDLOP_EvdevJoystick *dev);

typedef struct SDLOP_SuppressedDevice
{
    char path[PATH_MAX];
    Uint16 vendor;
    Uint16 product;
    Uint16 bus;
    char uniq[64];   /* for a diagnostic: which pad this node belonged to */
    struct SDLOP_SuppressedDevice *next;
} SDLOP_SuppressedDevice;

static SDLOP_SuppressedDevice *suppressed_devices;

static bool suppressed_known(const char *path)
{
    for (SDLOP_SuppressedDevice *s = suppressed_devices; s; s = s->next) {
        if (SDL_strcmp(s->path, path) == 0) {
            return true;
        }
    }
    return false;
}

/* Called by the hidraw backend once it owns a pad. Finds the evdev node for the
 * same physical device (same vendor, product and bus), closes it, and returns
 * its path so the caller can hand it back later. Returns false when no such
 * node was found, which is not an error: a pad with no evdev node at all is
 * exactly what a hidraw-only device looks like. */
bool SDLOP_EvdevSuppressDevice(Uint16 vendor, Uint16 product, Uint16 bus,
                               const char *uniq, const char *phys,
                               char *path_out, size_t path_len)
{
    SDLOP_EvdevJoystick *match = NULL;
    SDLOP_EvdevJoystick *fallback = NULL;

    if (path_out && path_len) {
        path_out[0] = '\0';
    }

    SDL_LockJoysticks();
    for (SDLOP_EvdevJoystick *d = devices; d; d = d->next) {
        bool same_model;

        if (!d->joystick) {
            continue;
        }
        same_model = (d->joystick->vendor == vendor &&
                      d->joystick->product == product &&
                      (bus == 0 || d->joystick->bus == bus));
        if (!same_model) {
            continue;
        }

        /* Two pads of the same model must not take each other's node, so when
         * both sides carry an identity, it has to agree. HID_UNIQ is the MAC
         * address on Bluetooth; on USB it is usually empty, and HID_PHYS is
         * then the only thing that tells two identical wired pads apart. */
        if (uniq && uniq[0] && d->uniq[0]) {
            if (SDL_strcmp(uniq, d->uniq) == 0) {
                match = d;
                break;
            }
            continue; /* same model, demonstrably a different pad */
        }
        if (phys && phys[0] && d->phys[0]) {
            if (SDL_strcmp(phys, d->phys) == 0) {
                match = d;
                break;
            }
            continue;
        }

        /* No identity to compare: remember the first candidate, but only use
         * it if no pad matched by identity. */
        if (!fallback) {
            fallback = d;
        }
    }
    if (!match) {
        match = fallback;
    }
    if (match && suppressed_known(match->path)) {
        /* Already taken by an earlier node of the same pad. Suppressing it
         * twice would leave two entries, and the first release would hand the
         * node back while the pad is still owned by hidraw. */
        match = NULL;
    }
    if (match) {
        SDLOP_SuppressedDevice *s = (SDLOP_SuppressedDevice *)SDL_calloc(1, sizeof(*s));
        if (!s) {
            /* No room to remember the node. Do not close it: an evdev node
             * that was closed with no record of it is a pad the user cannot
             * get back, and a duplicate controller is the lesser fault. */
            match = NULL;
        } else {
            SDL_strlcpy(s->path, match->path, sizeof(s->path));
            s->vendor = vendor;
            s->product = product;
            s->bus = bus;
            SDL_strlcpy(s->uniq, uniq ? uniq : "", sizeof(s->uniq));
            s->next = suppressed_devices;
            suppressed_devices = s;
            if (path_out && path_len) {
                SDL_strlcpy(path_out, match->path, path_len);
            }
        }
    }
    SDL_UnlockJoysticks();

    if (match) {
        /* remove_device() announces a removal to the application and frees the
         * node; the joystick object survives while a handle to it is open,
         * which SDL allows. */
        remove_device(match);
        return true;
    }
    return false;
}

/* The hidraw backend gave up on a pad: let evdev claim it again. */
void SDLOP_EvdevReleaseSuppressed(const char *path)
{
    SDLOP_SuppressedDevice **link;

    if (!path) {
        return;
    }
    SDL_LockJoysticks();
    link = &suppressed_devices;
    while (*link && SDL_strcmp((*link)->path, path) != 0) {
        link = &(*link)->next;
    }
    if (*link) {
        SDLOP_SuppressedDevice *gone = *link;
        *link = gone->next;
        SDL_free(gone);
    }
    SDL_UnlockJoysticks();

    /* Force a rescan so the node is picked up again on the next pump. */
    last_scan_ns = 0;
}

/* Non-joystick event nodes are expensive to probe: on this system opening and
 * closing all of the keyboard/mouse nodes takes ~140 ms. Remember devices that
 * failed the joystick probe so periodic rescans only stat() them. The
 * inode/ctime test makes a recreated node with the same event number get
 * probed again. */
typedef struct SDLOP_RejectedDevice
{
    char path[PATH_MAX];
    dev_t rdev;
    ino_t ino;
    struct timespec ctime;
    struct SDLOP_RejectedDevice *next;
} SDLOP_RejectedDevice;

static SDLOP_RejectedDevice *rejected;

/* The kernel's own unit, as SDL3's evdev backend uses it
 * (src/joystick/linux/SDL_sysjoystick.c: values are scaled by
 * absinfo.resolution, gravity being 9.80665 m/s^2 and a degree pi/180 rad).
 *
 * absinfo.resolution is counts per unit: counts per g for an accelerometer,
 * counts per deg/s for a gyro. A real sensor node *does* report it --
 * hid-playstation follows input_set_abs_params() with
 * input_abs_set_res(sensors, ABS_X, DS_ACC_RES_PER_G) and the gyro equivalent
 * (drivers/hid/hid-playstation.c:928-938) -- so a DualShock/DualSense pad gets
 * its resolution from the device and never touches the default below.
 *
 * The default therefore only covers nodes that leave resolution at 0, which a
 * raw uinput device does. It is set to the same numbers those pads report, so
 * that a node which cannot say still lands in the right units rather than
 * being off by orders of magnitude: 8192 counts per g and 1024 counts per
 * deg/s (DS_ACC_RES_PER_G / DS_GYRO_RES_PER_DEG_S), over the +-32768 counts
 * the driver declares, i.e. 4g and 2048 deg/s full scale.
 * tests/test_gamepad_sensors.c checks both halves: the default path, and a
 * fixture that reports 8192 explicitly and must convert identically. */
#define SDLOP_EVDEV_STANDARD_GRAVITY 9.80665f
#define SDLOP_EVDEV_DEG2RAD          0.017453292519943295f
/* The divisor below is counts per unit, matching the units absinfo carries
 * (which the drivers above leave at 0, hence these). */
#define SDLOP_EVDEV_ACCEL_RES_DEFAULT 8192.0f  /* counts per g */
#define SDLOP_EVDEV_GYRO_RES_DEFAULT  1024.0f  /* counts per deg/s */

static bool bit_set(const Uint8 *bits, size_t bytes, unsigned int bit)
{
    if (!bits || bit / 8 >= bytes) {
        return false;
    }
    return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

static Sint16 scale_axis(int value, int min, int max)
{
    if (max <= min) {
        return 0;
    }
    long long scaled = ((long long)(value - min) * 65535LL) / (max - min) - 32768LL;
    if (scaled < -32768) scaled = -32768;
    if (scaled > 32767) scaled = 32767;
    return (Sint16)scaled;
}

static Uint8 hat_from_raw(int x, int y, int xmin, int xmax, int ymin, int ymax)
{
    Uint8 value = SDL_HAT_CENTERED;
    int xmid = (xmin + xmax) / 2;
    int ymid = (ymin + ymax) / 2;
    int xdead = (xmax - xmin) / 4;
    int ydead = (ymax - ymin) / 4;
    if (x < xmid - xdead) value |= SDL_HAT_LEFT;
    if (x > xmid + xdead) value |= SDL_HAT_RIGHT;
    if (y < ymid - ydead) value |= SDL_HAT_UP;
    if (y > ymid + ydead) value |= SDL_HAT_DOWN;
    return value;
}

static SDL_GamepadType gamepad_type_from_name(const char *name)
{
    if (!name) {
        return SDL_GAMEPAD_TYPE_STANDARD;
    }
    if (strstr(name, "DualSense") || strstr(name, "PS5")) return SDL_GAMEPAD_TYPE_PS5;
    if (strstr(name, "DualShock 4") || strstr(name, "PS4")) return SDL_GAMEPAD_TYPE_PS4;
    if (strstr(name, "DualShock 3") || strstr(name, "PS3")) return SDL_GAMEPAD_TYPE_PS3;
    if (strstr(name, "Switch Pro")) return SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO;
    if (strstr(name, "Joy-Con (L)")) return SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT;
    if (strstr(name, "Joy-Con (R)")) return SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT;
    if (strstr(name, "Xbox One") || strstr(name, "Xbox Series")) return SDL_GAMEPAD_TYPE_XBOXONE;
    if (strstr(name, "Xbox")) return SDL_GAMEPAD_TYPE_XBOX360;
    if (strstr(name, "GameCube")) return SDL_GAMEPAD_TYPE_GAMECUBE;
    if (strstr(name, "Steam")) return SDL_GAMEPAD_TYPE_STEAM;
    return SDL_GAMEPAD_TYPE_STANDARD;
}

static bool duplicate_button(Uint16 *buttons, int count, Uint16 code)
{
    for (int i = 0; i < count; ++i) {
        if (buttons[i] == code) return true;
    }
    return false;
}

/* Open one event node and describe it. Returns true only for devices that
   look like joysticks or gamepads; keyboards, mice and touch devices are
   deliberately left to SDLop's keyboard/mouse backends. */
static bool probe_device(const char *path, bool fd_writable, SDLop_JoystickDeviceDesc *desc, char *name_out,
                         SDLop_JoystickAxisInfo *axes, Sint16 *axes_initial, int *num_axes,
                         Uint16 *buttons, bool *buttons_initial, int *num_buttons,
                         SDLop_JoystickHatInfo *hats, Uint8 *hats_initial,
                         int hat_min[SDLOP_MAX_HATS][2], int hat_max[SDLOP_MAX_HATS][2],
                         int *num_hats, int fd)
{
    static const Uint16 axis_codes[] = {
        ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ,
        ABS_THROTTLE, ABS_RUDDER, ABS_WHEEL, ABS_GAS, ABS_BRAKE
    };
    static const Uint16 hat_codes[SDLOP_MAX_HATS][2] = {
        { ABS_HAT0X, ABS_HAT0Y }, { ABS_HAT1X, ABS_HAT1Y },
        { ABS_HAT2X, ABS_HAT2Y }, { ABS_HAT3X, ABS_HAT3Y }
    };
    static const Uint16 button_codes[] = {
        BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH,
        BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE,
        BTN_THUMBL, BTN_THUMBR,
        BTN_TRIGGER, BTN_THUMB, BTN_THUMB2, BTN_TOP, BTN_TOP2,
        BTN_PINKIE, BTN_BASE, BTN_BASE2, BTN_BASE3, BTN_BASE4, BTN_BASE5, BTN_BASE6,
        BTN_TRIGGER_HAPPY1, BTN_TRIGGER_HAPPY2, BTN_TRIGGER_HAPPY3, BTN_TRIGGER_HAPPY4,
        BTN_TRIGGER_HAPPY5, BTN_TRIGGER_HAPPY6, BTN_TRIGGER_HAPPY7, BTN_TRIGGER_HAPPY8,
        BTN_TRIGGER_HAPPY9, BTN_TRIGGER_HAPPY10, BTN_TRIGGER_HAPPY11, BTN_TRIGGER_HAPPY12,
        BTN_TRIGGER_HAPPY13, BTN_TRIGGER_HAPPY14, BTN_TRIGGER_HAPPY15, BTN_TRIGGER_HAPPY16,
        BTN_TRIGGER_HAPPY17, BTN_TRIGGER_HAPPY18, BTN_TRIGGER_HAPPY19, BTN_TRIGGER_HAPPY20
    };

    Uint8 abs_bits[(ABS_MAX + 8) / 8];
    Uint8 key_bits[(KEY_MAX + 8) / 8];
    Uint8 key_state[(KEY_MAX + 8) / 8];
    char name[128];
    struct input_id ids;
    SDL_zero(abs_bits);
    SDL_zero(key_bits);
    SDL_zero(key_state);
    SDL_zero(name);
    SDL_zero(ids);

    if (ioctl(fd, EVIOCGID, &ids) < 0 ||
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0 ||
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0 ||
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0 ||
        ioctl(fd, EVIOCGKEY(sizeof(key_state)), key_state) < 0) {
        return false;
    }

    /* Motion sensors on a joystick node.
     *
     * worth knowing: on stock Linux, a DualShock/DualSense accelerometer and
     * gyroscope are not on the evdev node at all -- hid-playstation keeps them
     * behind hidraw, which is where SDL3's hidapi backends read them. So this
     * only ever fires for a node that really does carry motion axes, and the
     * rules must never eat an ordinary pad's sticks. Both are therefore
     * conservative:
     *
     *   accelerometer: ABS_X/Y/Z *and* INPUT_PROP_ACCELEROMETER. Without the
     *     kernel's own flag, ABS_X/Y/Z are simply the left stick.
     *   gyroscope: ABS_RX/RY/RZ *and* the same INPUT_PROP_ACCELEROMETER tag.
     *
     * The gyro needs the property tag for the same reason the accelerometer
     * does, and an earlier version of this rule did not require it. "The node
     * has ABS_RX/RY/RZ" means nothing on its own: xpad (drivers/input/
     * joystick/xpad.c, xpad_abs + xpad_abs_triggers) exports exactly
     * ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ for a wired Xbox 360 pad,
     * where RX/RY are the right stick and RZ is the right trigger. Treating
     * those as a gyro deleted the right stick of the single most common pad on
     * Linux -- the camera axis in most games -- and additionally made
     * SDL_GamepadHasSensor(GYRO) report true on a pad with no gyro at all.
     *
     * SDL3 uses ABS_RX/RY/RZ for the gyro too, but it reads the *paired sensor
     * node* (linux/SDL_sysjoystick.c:1417-1446), never the pad's own node,
     * which is why the same rule is safe there and was not safe here. On stock
     * Linux a DualShock's IMU is behind hidraw anyway, not on an evdev node.
     *
     * Getting this wrong is expensive in both directions, and not equally: an
     * axis dropped here stops working entirely, whereas a sensor left
     * unrecognised only stays unsupported. So when a node is ambiguous, keep
     * the axis. */
    bool sensor_axis[ABS_CNT];
    SDL_zero(sensor_axis);
    {
        const bool has_xyz = bit_set(abs_bits, sizeof(abs_bits), ABS_X) &&
                             bit_set(abs_bits, sizeof(abs_bits), ABS_Y) &&
                             bit_set(abs_bits, sizeof(abs_bits), ABS_Z);
        const bool has_rxyz = bit_set(abs_bits, sizeof(abs_bits), ABS_RX) &&
                              bit_set(abs_bits, sizeof(abs_bits), ABS_RY) &&
                              bit_set(abs_bits, sizeof(abs_bits), ABS_RZ);
        Uint8 prop_bits[(INPUT_PROP_MAX + 8) / 8];
        bool accel_prop = false;

        SDL_zero(prop_bits);
        if (ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits) >= 0) {
            accel_prop = bit_set(prop_bits, sizeof(prop_bits), INPUT_PROP_ACCELEROMETER);
        }
        if (has_xyz && accel_prop) {
            sensor_axis[ABS_X] = sensor_axis[ABS_Y] = sensor_axis[ABS_Z] = true;
        }
        /* Same tag required. Without it these three codes are a right stick and
         * a trigger far more often than they are a gyroscope. */
        if (has_rxyz && accel_prop) {
            sensor_axis[ABS_RX] = sensor_axis[ABS_RY] = sensor_axis[ABS_RZ] = true;
        }
    }

    /* Does the kernel expose a rumble effect on this device? FF_RUMBLE is the
     * standard one for gamepads with two motors (strong/weak); FF_SINE is the
     * fallback SDL3 also accepts (linux/SDL_sysjoystick.c:1466-1471). */
    bool has_rumble = false;
    {
        Uint8 ff_bits[(FF_MAX + 8) / 8];
        SDL_zero(ff_bits);
        if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff_bits)), ff_bits) >= 0) {
            has_rumble = bit_set(ff_bits, sizeof(ff_bits), FF_RUMBLE) ||
                         bit_set(ff_bits, sizeof(ff_bits), FF_SINE);
        }
        /* Claiming rumble on a descriptor that cannot be written would turn a
         * working API into a guaranteed EBADF. */
        if (!fd_writable) {
            has_rumble = false;
        }
    }

    bool has_gamepad_button = bit_set(key_bits, sizeof(key_bits), BTN_GAMEPAD) ||
                              bit_set(key_bits, sizeof(key_bits), BTN_SOUTH) ||
                              bit_set(key_bits, sizeof(key_bits), BTN_A) ||
                              bit_set(key_bits, sizeof(key_bits), BTN_START) ||
                              bit_set(key_bits, sizeof(key_bits), BTN_SELECT);
    bool has_joystick_button = bit_set(key_bits, sizeof(key_bits), BTN_JOYSTICK) ||
                               bit_set(key_bits, sizeof(key_bits), BTN_TRIGGER) ||
                               has_gamepad_button;
    if (!has_joystick_button) {
        return false;
    }

    *num_axes = 0;
    for (size_t i = 0; i < SDL_arraysize(axis_codes); ++i) {
        Uint16 code = axis_codes[i];
        if (*num_axes >= SDLOP_MAX_AXES || !bit_set(abs_bits, sizeof(abs_bits), code) ||
            sensor_axis[code]) {
            continue;
        }
        struct input_absinfo info;
        SDL_zero(info);
        if (ioctl(fd, EVIOCGABS(code), &info) < 0 || info.maximum <= info.minimum) {
            continue;
        }
        axes[*num_axes].code = code;
        axes[*num_axes].min = info.minimum;
        axes[*num_axes].max = info.maximum;
        axes_initial[*num_axes] = scale_axis(info.value, info.minimum, info.maximum);
        ++*num_axes;
    }

    *num_hats = 0;
    for (size_t i = 0; i < SDL_arraysize(hat_codes); ++i) {
        if (*num_hats >= SDLOP_MAX_HATS ||
            !bit_set(abs_bits, sizeof(abs_bits), hat_codes[i][0]) ||
            !bit_set(abs_bits, sizeof(abs_bits), hat_codes[i][1])) {
            continue;
        }
        struct input_absinfo xinfo, yinfo;
        SDL_zero(xinfo);
        SDL_zero(yinfo);
        if (ioctl(fd, EVIOCGABS(hat_codes[i][0]), &xinfo) < 0 ||
            ioctl(fd, EVIOCGABS(hat_codes[i][1]), &yinfo) < 0 ||
            xinfo.maximum < xinfo.minimum || yinfo.maximum < yinfo.minimum) {
            continue;
        }
        int h = *num_hats;
        hats[h].xcode = hat_codes[i][0];
        hats[h].ycode = hat_codes[i][1];
        hat_min[h][0] = xinfo.minimum; hat_max[h][0] = xinfo.maximum;
        hat_min[h][1] = yinfo.minimum; hat_max[h][1] = yinfo.maximum;
        hats_initial[h] = hat_from_raw(xinfo.value, yinfo.value,
                                       xinfo.minimum, xinfo.maximum,
                                       yinfo.minimum, yinfo.maximum);
        ++*num_hats;
    }

    *num_buttons = 0;
    for (size_t i = 0; i < SDL_arraysize(button_codes); ++i) {
        Uint16 code = button_codes[i];
        if (*num_buttons >= SDLOP_MAX_BUTTONS ||
            !bit_set(key_bits, sizeof(key_bits), code) ||
            duplicate_button(buttons, *num_buttons, code)) {
            continue;
        }
        buttons[*num_buttons] = code;
        buttons_initial[*num_buttons] = bit_set(key_state, sizeof(key_state), code);
        ++*num_buttons;
    }

    /* A device whose only absolute axes are motion sensors still is a gamepad
     * if it has gamepad buttons. Requiring two axes here unconditionally
     * dropped exactly that device: a pad with ABS_X/Y/Z tagged as an
     * accelerometer and ABS_RX/RY/RZ as a gyro has *no* axes left once the
     * sensors are taken out, and it never reached SDL at all. */
    const bool has_motion_sensor = sensor_axis[ABS_X] || sensor_axis[ABS_RX];
    if (*num_axes < 2 && *num_hats == 0 && !(has_motion_sensor && *num_buttons > 0)) {
        return false; /* not a joystick-like absolute device */
    }
    if (*num_buttons == 0) {
        return false;
    }

    /* Same exception as the gate above: gamepad buttons make it a gamepad even
     * when the only axes it had turned out to be motion sensors. */
    bool is_gamepad = has_gamepad_button &&
                      (*num_axes >= 2 || *num_hats > 0 || has_motion_sensor);
    SDL_zero(*desc);
    /* desc is consumed after probe_device returns; copy the kernel name into
       caller-owned storage instead of leaving a dangling stack pointer. */
    SDL_snprintf(name_out, SDLOP_MAX_NAME, "%s", name[0] ? name : "Unknown Joystick");
    desc->name = name_out;
    desc->path = path;
    desc->bus = ids.bustype;
    desc->vendor = ids.vendor;
    desc->product = ids.product;
    desc->version = ids.version;
    desc->type = is_gamepad ? SDL_JOYSTICK_TYPE_GAMEPAD : SDL_JOYSTICK_TYPE_UNKNOWN;
    desc->is_gamepad = is_gamepad;
    desc->gamepad_type = gamepad_type_from_name(name);
    desc->axes = axes;
    desc->num_axes = *num_axes;
    desc->axes_initial = axes_initial;
    desc->buttons = buttons;
    desc->num_buttons = *num_buttons;
    desc->buttons_initial = buttons_initial;
    desc->hats = hats;
    desc->num_hats = *num_hats;
    desc->hats_initial = hats_initial;
    desc->has_rumble = has_rumble;
    /* Triggers rumble only where the kernel gives them their own motors, which
     * this backend has no way to tell apart from the main ones, so it does not
     * claim it. SDL3's evdev backend answers SDL_Unsupported() here too
     * (LINUX_JoystickRumbleTriggers). */
    desc->has_trigger_rumble = false;
    desc->num_sensors = 0;
    desc->sensor_rate = 0.0f;
    if (sensor_axis[ABS_X]) {
        desc->sensor_types[desc->num_sensors++] = SDL_SENSOR_ACCEL;
        /* Remember which ABS code carries each sample value: the accelerometer
         * is not always on ABS_X/Y/Z. Reading the codes back from the axis
         * list would not work, because sensor axes are deliberately kept out
         * of it -- that is exactly what made every gyro sample read as 0. */
        desc->sensor_codes[desc->num_sensors - 1][0] = ABS_X;
        desc->sensor_codes[desc->num_sensors - 1][1] = ABS_Y;
        desc->sensor_codes[desc->num_sensors - 1][2] = ABS_Z;
    }
    if (sensor_axis[ABS_RX]) {
        desc->sensor_types[desc->num_sensors++] = SDL_SENSOR_GYRO;
        desc->sensor_codes[desc->num_sensors - 1][0] = ABS_RX;
        desc->sensor_codes[desc->num_sensors - 1][1] = ABS_RY;
        desc->sensor_codes[desc->num_sensors - 1][2] = ABS_RZ;
    }
    /* evdev does not report a sample rate. SDL3 passes 0.0f for its Linux
     * sensors (SDL_PrivateJoystickAddSensor(joystick, SDL_SENSOR_GYRO, 0.0f),
     * src/joystick/linux/SDL_sysjoystick.c:1628), so match that rather than
     * inventing a number an application might scale its timings by. */
    desc->sensor_rate = 0.0f;
    return true;
}

static bool device_known(const char *path, dev_t rdev)
{
    for (SDLOP_EvdevJoystick *d = devices; d; d = d->next) {
        if ((rdev && d->rdev == rdev) || strcmp(d->path, path) == 0) {
            return true;
        }
    }
    return false;
}

static bool rejected_matches(const SDLOP_RejectedDevice *r, const struct stat *st)
{
    return r->rdev == st->st_rdev && r->ino == st->st_ino &&
           r->ctime.tv_sec == st->st_ctim.tv_sec &&
           r->ctime.tv_nsec == st->st_ctim.tv_nsec;
}

static bool rejected_known(const char *path, const struct stat *st)
{
    for (SDLOP_RejectedDevice *r = rejected; r; r = r->next) {
        if (strcmp(r->path, path) == 0 && rejected_matches(r, st)) {
            return true;
        }
    }
    return false;
}

static void reject_device(const char *path, const struct stat *st)
{
    if (rejected_known(path, st)) {
        return;
    }
    SDLOP_RejectedDevice *r = (SDLOP_RejectedDevice *)SDL_calloc(1, sizeof(*r));
    if (!r) {
        return;
    }
    SDL_snprintf(r->path, sizeof(r->path), "%s", path);
    r->rdev = st->st_rdev;
    r->ino = st->st_ino;
    r->ctime = st->st_ctim;
    r->next = rejected;
    rejected = r;
}

static void prune_rejected_devices(void)
{
    for (SDLOP_RejectedDevice **link = &rejected; *link;) {
        SDLOP_RejectedDevice *r = *link;
        struct stat st;
        if (stat(r->path, &st) != 0 || !S_ISCHR(st.st_mode) || !rejected_matches(r, &st)) {
            *link = r->next;
            SDL_free(r);
        } else {
            link = &r->next;
        }
    }
}

static void clear_rejected_devices(void)
{
    while (rejected) {
        SDLOP_RejectedDevice *r = rejected;
        rejected = r->next;
        SDL_free(r);
    }
}

static void forget_rejected_device(const char *path)
{
    for (SDLOP_RejectedDevice **link = &rejected; *link;) {
        SDLOP_RejectedDevice *r = *link;
        if (strcmp(r->path, path) == 0) {
            *link = r->next;
            SDL_free(r);
        } else {
            link = &r->next;
        }
    }
}

static bool is_event_node(const char *name)
{
    if (!name || strncmp(name, "event", 5) != 0 || name[5] < '0' || name[5] > '9') {
        return false;
    }
    for (const char *p = name + 5; *p; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    return true;
}

static void remove_device(SDLOP_EvdevJoystick *dev)
{
    SDL_LockJoysticks();
    SDLOP_EvdevJoystick **link = &devices;
    while (*link && *link != dev) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = dev->next;
    }
    SDL_UnlockJoysticks();

    SDL_Joystick *joystick = dev->joystick;
    if (joystick) {
        joystick->driverdata = NULL;
    }
    /* Stop and free any uploaded rumble effect before the descriptor goes.
     * Without this the kernel keeps the effect allocated for as long as the
     * device exists, and a rumble still playing when the joystick is closed
     * carries on. EVIOCRMFF is best effort: a dead node is the usual reason it
     * fails here, and there is nothing to report at teardown. */
    if (dev->fd >= 0) {
        if (dev->ff_effect_id >= 0) {
            struct input_event stop;
            SDL_zero(stop);
            stop.type = EV_FF;
            stop.code = (Uint16)dev->ff_effect_id;
            stop.value = 0;
            (void)write(dev->fd, &stop, sizeof(stop));
            (void)ioctl(dev->fd, EVIOCRMFF, (int)dev->ff_effect_id);
            dev->ff_effect_id = -1;
        }
        close(dev->fd);
    }
    SDL_free(dev);
    if (joystick) {
        SDLOP_JoystickRemoveDevice(joystick);
    }
}

static void remove_device_by_path(const char *path)
{
    for (SDLOP_EvdevJoystick *d = devices; d; d = d->next) {
        if (strcmp(d->path, path) == 0) {
            remove_device(d);
            return;
        }
    }
}

static void add_device(const char *path)
{
    struct stat st;
    dev_t rdev = 0;
    bool have_stat = (stat(path, &st) == 0 && S_ISCHR(st.st_mode));
    if (have_stat) {
        rdev = st.st_rdev;
    }
    if (suppressed_known(path)) {
        return; /* the hidraw backend owns this pad */
    }
    if (device_known(path, rdev)) {
        return;
    }
    if (have_stat && rejected_known(path, &st)) {
        return;
    }

    /* Read *and* write. Force feedback needs both: EVIOCSFF uploads an effect
     * and the EV_FF write starts or stops it, and the kernel rejects both on a
     * read-only descriptor with EBADF. Opening read-only was invisible until
     * rumble was implemented -- every rumble call failed at the write with
     * "Bad file descriptor", which reads like a device problem rather than a
     * descriptor one. Falls back to read-only for a node that cannot be
     * written (a device whose permissions are stricter than its parent), and
     * then reports no rumble instead of claiming it. */
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    bool fd_writable = true;
    if (fd < 0) {
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        fd_writable = false;
    }
    if (fd < 0) {
        return;
    }

    SDLop_JoystickDeviceDesc desc;
    char name[SDLOP_MAX_NAME];
    SDLop_JoystickAxisInfo axes[SDLOP_MAX_AXES];
    SDLop_JoystickHatInfo hats[SDLOP_MAX_HATS];
    Sint16 axes_initial[SDLOP_MAX_AXES];
    Uint16 buttons[SDLOP_MAX_BUTTONS];
    bool buttons_initial[SDLOP_MAX_BUTTONS];
    Uint8 hats_initial[SDLOP_MAX_HATS];
    int hat_min[SDLOP_MAX_HATS][2], hat_max[SDLOP_MAX_HATS][2];
    int num_axes = 0, num_buttons = 0, num_hats = 0;
    bool probed = probe_device(path, fd_writable, &desc, name, axes, axes_initial, &num_axes,
                               buttons, buttons_initial, &num_buttons,
                               hats, hats_initial, hat_min, hat_max, &num_hats, fd);
    if (!probed) {
        if (have_stat) {
            reject_device(path, &st);
        }
        close(fd);
        return;
    }

    SDLOP_EvdevJoystick *dev = (SDLOP_EvdevJoystick *)SDL_calloc(1, sizeof(*dev));
    if (!dev) {
        close(fd);
        return;
    }
    dev->fd = fd;
    dev->rdev = rdev;
    dev->ff_effect_id = -1;
    SDL_snprintf(dev->path, sizeof(dev->path), "%s", path);
    /* Per-pad identity, best effort: not every driver provides uniq or phys,
     * and an empty string is not an error. */
    if (ioctl(fd, EVIOCGUNIQ(sizeof(dev->uniq) - 1), dev->uniq) < 0) {
        dev->uniq[0] = '\0';
    }
    if (ioctl(fd, EVIOCGPHYS(sizeof(dev->phys) - 1), dev->phys) < 0) {
        dev->phys[0] = '\0';
    }
    for (int slot = 0; slot < 2; ++slot) {
        for (int a = 0; a < 3; ++a) {
            dev->sensor_res[slot][a] = slot == 0 ? SDLOP_EVDEV_ACCEL_RES_DEFAULT
                                                 : SDLOP_EVDEV_GYRO_RES_DEFAULT;
        }
    }
    for (int s2 = 0; s2 < desc.num_sensors; ++s2) {
        const int slot = desc.sensor_types[s2] == SDL_SENSOR_ACCEL ? 0 : 1;
        for (int a = 0; a < 3; ++a) {
            struct input_absinfo info;
            SDL_zero(info);
            /* ABS_X is 0, so there is no "unset" value to test against: all
             * three codes are always valid for a sensor we announced. */
            if (ioctl(fd, EVIOCGABS(desc.sensor_codes[s2][a]), &info) >= 0 && info.resolution > 0) {
                dev->sensor_res[slot][a] = (float)info.resolution;
            }
        }
    }
    for (int i = 0; i < num_hats; ++i) {
        dev->hat_min[i][0] = hat_min[i][0];
        dev->hat_max[i][0] = hat_max[i][0];
        dev->hat_min[i][1] = hat_min[i][1];
        dev->hat_max[i][1] = hat_max[i][1];
        dev->hat_raw[i][0] = hat_min[i][0];
        dev->hat_raw[i][1] = hat_min[i][1];
    }
    dev->joystick = SDLOP_JoystickAddDevice(&desc, dev);
    if (!dev->joystick) {
        close(fd);
        SDL_free(dev);
        return;
    }
    SDL_LockJoysticks();
    dev->next = devices;
    devices = dev;
    SDL_UnlockJoysticks();
}

static void scan_devices(void)
{
    struct stat dir_st;
    bool have_dir_st = (stat("/dev/input", &dir_st) == 0);

    last_scan_ns = SDL_GetTicksNS();
    if (have_dir_st) {
        last_input_dir_mtime = dir_st.st_mtime;
    }

    /* Drop cached negative probes for nodes that vanished or were recreated. */
    prune_rejected_devices();

    /* Remove devices whose node disappeared. */
    for (SDLOP_EvdevJoystick *dev = devices; dev;) {
        SDLOP_EvdevJoystick *next = dev->next;
        struct stat st;
        if (stat(dev->path, &st) != 0 || (dev->rdev && st.st_rdev != dev->rdev)) {
            remove_device(dev);
        }
        dev = next;
    }

    DIR *dir = opendir("/dev/input");
    if (!dir) {
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!is_event_node(entry->d_name)) {
            continue;
        }
        char path[PATH_MAX];
        SDL_snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        add_device(path);
    }
    closedir(dir);
}

/* SDL3's fallback: only walk /dev/input again when the directory changed, and
 * never more often than the detection interval. Inotify makes this a safety
 * net rather than the primary hotplug mechanism. */
static void maybe_scan_devices(void)
{
    Uint64 now = SDL_GetTicksNS();
    if (now - last_scan_ns < SDLOP_RESCAN_NS) {
        return;
    }
    struct stat st;
    if (stat("/dev/input", &st) == 0 && st.st_mtime == last_input_dir_mtime) {
        last_scan_ns = now;
        return;
    }
    scan_devices();
}

static void init_inotify(void)
{
    inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_fd < 0) {
        return;
    }
    /* SDL3 also watches IN_ATTRIB: udev may change permissions after node
     * creation, which is exactly when a previously unreadable node becomes
     * openable. */
    if (inotify_add_watch(inotify_fd, "/dev/input",
                          IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB) < 0) {
        close(inotify_fd);
        inotify_fd = -1;
    }
}

static void quit_inotify(void)
{
    if (inotify_fd >= 0) {
        close(inotify_fd);
        inotify_fd = -1;
    }
}

static void drain_inotify(void)
{
    if (inotify_fd < 0) {
        return;
    }

    union
    {
        struct inotify_event event;
        char storage[4096];
    } buf;
    bool overflow = false;

    for (;;) {
        ssize_t bytes = read(inotify_fd, &buf, sizeof(buf));
        if (bytes <= 0) {
            break;
        }
        size_t remain = (size_t)bytes;
        char *p = buf.storage;
        while (remain >= sizeof(struct inotify_event)) {
            struct inotify_event *ev = (struct inotify_event *)p;
            size_t len = sizeof(struct inotify_event) + ev->len;
            if (len > remain) {
                break;
            }
            if (ev->mask & IN_Q_OVERFLOW) {
                overflow = true;
            } else if (ev->len > 0 && is_event_node(ev->name)) {
                char path[PATH_MAX];
                SDL_snprintf(path, sizeof(path), "/dev/input/%s", ev->name);
                if (ev->mask & (IN_CREATE | IN_MOVED_TO | IN_ATTRIB)) {
                    forget_rejected_device(path);
                    add_device(path);
                } else if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) {
                    forget_rejected_device(path);
                    remove_device_by_path(path);
                }
            }
            p += len;
            remain -= len;
        }
    }
    if (overflow) {
        scan_devices();
    }
}

/* Map an evdev ABS code onto its index inside the 3-value sensor frame. The
 * accelerometer lives on ABS_X/Y/Z and the gyroscope on ABS_RX/RY/RZ, in that
 * order, so both start at data[0]. Returns NULL when the code is not one of
 * this device's sensor axes. */
static SDL_SensorType sensor_type_for_code(SDL_Joystick *joystick, Uint16 code,
                                          int *index, int *slot)
{
    static const SDL_SensorType types[] = { SDL_SENSOR_ACCEL, SDL_SENSOR_GYRO };

    /* Ask each announced sensor which of its three input codes this is. The
     * accelerometer is not always on ABS_X/Y/Z, so matching on code ranges
     * would silently drop a sensor sitting anywhere else. */
    for (size_t t = 0; t < SDL_arraysize(types); ++t) {
        SDLop_JoystickSensorInfo *sensor = SDLOP_JoystickSensor(joystick, types[t]);
        if (!sensor) {
            continue;
        }
        for (int i = 0; i < 3; ++i) {
            if (sensor->codes[i] == code) {
                *index = i;
                *slot = (int)t;
                return types[t];
            }
        }
    }
    return SDL_SENSOR_UNKNOWN;
}

static bool read_events(SDLOP_EvdevJoystick *dev)
{
    struct input_event events[64];
    ssize_t got = read(dev->fd, events, sizeof(events));
    if (got <= 0) {
        return false;
    }
    SDL_Joystick *joystick = dev->joystick;
    if (!joystick) {
        return false;
    }
    bool changed = false;
    int count = (int)(got / sizeof(events[0]));
    for (int i = 0; i < count; ++i) {
        const struct input_event *ev = &events[i];
        if (ev->type == EV_ABS) {
            bool is_x = false;
            int hat;
            int sensor_index = 0;
            int sensor_slot = 0;
            SDL_SensorType sensor_type = sensor_type_for_code(joystick, ev->code, &sensor_index, &sensor_slot);
            /* Sensor axes are consumed here and never reach the axis list: the
             * kernel reports them already in SI-ish units (g scaled to
             * -32768..32767 for an accelerometer is what hidapi receivers
             * produce, but evdev gamepads report m/s^2 * 1000). Scale to the
             * SDL_Sensor units of m/s^2 and rad/s, then hand the whole frame
             * over once the EV_SYN arrives, so the three axes of one sample
             * are never seen half-updated. */
            if (sensor_type != SDL_SENSOR_UNKNOWN) {
                {
                    /* Scale to the units SDL_Sensor.h documents: m/s^2 for an
                     * accelerometer, rad/s for a gyroscope. This is the same
                     * conversion SDL3's own evdev joystick backend uses
                     * (src/joystick/linux/SDL_sysjoystick.c, accel and gyro
                     * branches: 2G / 1000 and 2000DPS / 1000 respectively). */
                    if (sensor_type == SDL_SENSOR_ACCEL) {
                        dev->sensor_value[sensor_slot][sensor_index] =
                            (float)ev->value * SDLOP_EVDEV_STANDARD_GRAVITY / dev->sensor_res[sensor_slot][sensor_index];
                    } else {
                        dev->sensor_value[sensor_slot][sensor_index] =
                            (float)ev->value * SDLOP_EVDEV_DEG2RAD / dev->sensor_res[sensor_slot][sensor_index];
                    }
                    dev->sensor_pending[sensor_slot] = true;
                    changed = true;
                }
                continue;
            }
            hat = SDLOP_JoystickHatIndex(joystick, ev->code, &is_x);
            if (hat >= 0 && hat < SDLOP_MAX_HATS) {
                dev->hat_raw[hat][is_x ? 0 : 1] = ev->value;
                Uint8 value = hat_from_raw(dev->hat_raw[hat][0], dev->hat_raw[hat][1],
                                           dev->hat_min[hat][0], dev->hat_max[hat][0],
                                           dev->hat_min[hat][1], dev->hat_max[hat][1]);
                SDLOP_JoystickSendHat(joystick, (Uint8)hat, value);
                changed = true;
            } else {
                int axis = SDLOP_JoystickAxisIndex(joystick, ev->code);
                if (axis >= 0) {
                    SDLOP_JoystickSendAxis(joystick, (Uint8)axis,
                                           scale_axis(ev->value, joystick->axis_min[axis], joystick->axis_max[axis]));
                    changed = true;
                }
            }
        } else if (ev->type == EV_KEY) {
            int button = SDLOP_JoystickButtonIndex(joystick, ev->code);
            if (button >= 0) {
                SDLOP_JoystickSendButton(joystick, (Uint8)button, ev->value != 0);
                changed = true;
            }
        } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
            for (int s = 0; s < 2; ++s) {
                if (dev->sensor_pending[s]) {
                    SDLOP_JoystickSendSensor(joystick,
                                             s == 0 ? SDL_SENSOR_ACCEL : SDL_SENSOR_GYRO,
                                             SDL_GetTicksNS(),
                                             dev->sensor_value[s], 3);
                    dev->sensor_pending[s] = false;
                }
            }
        }
    }
    return changed;
}

/* Upload (or update) the rumble effect and start or stop it. This is SDL3's
 * LINUX_JoystickRumble (src/joystick/linux/SDL_sysjoystick.c:1642-1687) with
 * the duration the caller asked for instead of SDL's maximum:
 *
 *   - the effect is a single FF_RUMBLE holding strong/weak magnitudes
 *   - EVIOCSFF uploads it; a failure means the kernel dropped the handle
 *     (device reset, effect stolen), so it is uploaded again from scratch
 *   - the effect is started by writing EV_FF with value 1
 *   - a duration of 0 means "until stopped", which for evdev is an effect
 *     with no replay length; otherwise the length is the duration and the
 *     kernel stops it by itself, so no timer is needed here
 *   - zero magnitudes with a zero duration is the documented stop
 */
static bool evdev_rumble(SDL_Joystick *joystick, Uint16 low_frequency,
                         Uint16 high_frequency, Uint32 duration_ms)
{
    SDLOP_EvdevJoystick *dev = (SDLOP_EvdevJoystick *)joystick->driverdata;
    struct ff_effect effect;
    struct input_event event;

    if (!dev || dev->fd < 0) {
        return SDL_Unsupported();
    }

    SDL_zero(effect);
    effect.type = FF_RUMBLE;
    effect.id = dev->ff_effect_id;
    effect.replay.length = (Uint16)(duration_ms > 0xFFFF ? 0xFFFF : duration_ms);
    effect.u.rumble.strong_magnitude = low_frequency;
    effect.u.rumble.weak_magnitude = high_frequency;

    if (ioctl(dev->fd, EVIOCSFF, &effect) < 0) {
        /* The kernel may have lost the effect; allocate a fresh one. */
        effect.id = -1;
        if (ioctl(dev->fd, EVIOCSFF, &effect) < 0) {
            return SDL_SetError("Couldn't update rumble effect: %s", strerror(errno));
        }
    }
    dev->ff_effect_id = effect.id;
    dev->ff_low = low_frequency;
    dev->ff_high = high_frequency;

    SDL_zero(event);
    event.type = EV_FF;
    event.code = (Uint16)effect.id;
    event.value = (low_frequency == 0 && high_frequency == 0) ? 0 : 1;
    if (write(dev->fd, &event, sizeof(event)) < 0) {
        return SDL_SetError("Couldn't start rumble effect: %s", strerror(errno));
    }
    return true;
}

static bool evdev_rumble_triggers(SDL_Joystick *joystick, Uint16 left, Uint16 right,
                                  Uint32 duration_ms)
{
    (void)joystick;
    (void)left;
    (void)right;
    (void)duration_ms;
    return SDL_Unsupported();
}

bool SDLOP_InitJoysticks(void)
{
    if (initialized) {
        return true;
    }
    initialized = true;
    sdlop_joystick_rumble_impl = evdev_rumble;
    sdlop_joystick_rumble_triggers_impl = evdev_rumble_triggers;
    last_scan_ns = 0;
    init_inotify();
    /* Start the hidraw backend first: it takes pads away from evdev as it
     * claims them, so scanning evdev first would briefly announce every Sony
     * pad twice -- an ADDED the application can see and act on. */
    SDLOP_HidrawInit();
    scan_devices();
    return true;
}

void SDLOP_QuitJoysticks(void)
{
    if (!initialized) {
        return;
    }
    while (devices) {
        remove_device(devices);
    }
    SDLOP_HidrawQuit();
    clear_rejected_devices();
    quit_inotify();
    SDLOP_JoystickQuitAllDevices();
    initialized = false;
}

bool SDLOP_JoysticksInitialized(void)
{
    return initialized;
}

int SDLOP_JoystickGetEventFDs(int *fds, int max_fds)
{
    int count = 0;
    if (inotify_fd >= 0 && max_fds > 0) {
        fds[count++] = inotify_fd;
    }
    for (SDLOP_EvdevJoystick *d = devices; d && count < max_fds; d = d->next) {
        fds[count++] = d->fd;
    }
    /* hidraw nodes too, so SDL_WaitEventTimeout() wakes on a HID report as
     * well as on an evdev packet. */
    if (count < max_fds) {
        count += SDLOP_HidrawGetEventFDs(fds + count, max_fds - count);
    }
    return count;
}

void SDLOP_JoystickPump(void)
{
    if (!initialized) {
        return;
    }
    SDLOP_HidrawPump();
    drain_inotify();
    maybe_scan_devices();

    struct pollfd pfds[SDLOP_MAX_EVDEV_JOYSTICKS];
    SDLOP_EvdevJoystick *devs[SDLOP_MAX_EVDEV_JOYSTICKS];
    int count = 0;
    for (SDLOP_EvdevJoystick *d = devices; d && count < SDLOP_MAX_EVDEV_JOYSTICKS; d = d->next) {
        pfds[count].fd = d->fd;
        pfds[count].events = POLLIN;
        pfds[count].revents = 0;
        devs[count] = d;
        ++count;
    }
    if (count == 0 || poll(pfds, (nfds_t)count, 0) <= 0) {
        return;
    }

    bool any_changed = false;
    for (int i = 0; i < count; ++i) {
        if (pfds[i].revents & POLLIN) {
            any_changed |= read_events(devs[i]);
        }
        if (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            remove_device(devs[i]);
            devs[i] = NULL; /* remove_device() freed it */
        }
    }
    if (any_changed) {
        for (int i = 0; i < count; ++i) {
            if (!devs[i] || !devs[i]->joystick) continue;
            SDL_Joystick *joystick = devs[i]->joystick;
            SDLOP_JoystickSendDeviceEvent(joystick, SDL_EVENT_JOYSTICK_UPDATE_COMPLETE);
            if (joystick->is_gamepad) {
                SDLOP_JoystickSendDeviceEvent(joystick, SDL_EVENT_GAMEPAD_UPDATE_COMPLETE);
            }
        }
    }
}
