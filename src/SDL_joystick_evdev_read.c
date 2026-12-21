/* SDLop - Linux evdev joystick event reading, sensors, rumble and
   backend entry points. Split from SDL_joystick_evdev.c. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "internal/sdlop_joystick_evdev_internal.h"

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
