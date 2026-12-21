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
#include "internal/sdlop_joystick_evdev_internal.h"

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


extern bool (*sdlop_joystick_rumble_impl)(SDL_Joystick *, Uint16, Uint16, Uint32);
extern bool (*sdlop_joystick_rumble_triggers_impl)(SDL_Joystick *, Uint16, Uint16, Uint32);


SDLOP_EvdevJoystick *devices;
bool initialized;
Uint64 last_scan_ns;
time_t last_input_dir_mtime;
int inotify_fd = -1;

/* Pads the hidraw backend has taken over. A DS4/DualSense appears on both
 * transports, and reporting both would give the application two controllers
 * and doubled input, so the evdev node for a pad that hidraw accepted is
 * closed here and skipped by the scanner. Keyed by the node path, which is
 * what the hidraw backend gets back and what it hands to us again if it has
 * to give the pad up. */


SDLOP_SuppressedDevice *suppressed_devices;

bool suppressed_known(const char *path)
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

SDLOP_RejectedDevice *rejected;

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
/* The divisor below is counts per unit, matching the units absinfo carries
 * (which the drivers above leave at 0, hence these). */

static bool bit_set(const Uint8 *bits, size_t bytes, unsigned int bit)
{
    if (!bits || bit / 8 >= bytes) {
        return false;
    }
    return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

Sint16 scale_axis(int value, int min, int max)
{
    if (max <= min) {
        return 0;
    }
    long long scaled = ((long long)(value - min) * 65535LL) / (max - min) - 32768LL;
    if (scaled < -32768) scaled = -32768;
    if (scaled > 32767) scaled = 32767;
    return (Sint16)scaled;
}

Uint8 hat_from_raw(int x, int y, int xmin, int xmax, int ymin, int ymax)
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
bool probe_device(const char *path, bool fd_writable, SDLop_JoystickDeviceDesc *desc, char *name_out,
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
