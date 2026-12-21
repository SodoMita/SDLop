/* SDLop - backend->core joystick input feeding (axis/button/hat/sensor
   senders, rumble/LED/effect). Split from SDL_joystick.c. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define SDL_MAIN_NOIMPL

#include "internal/sdlop_internal.h"
#include "internal/sdlop_joystick_internal.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_joystick.h>

#include <stdio.h>
#include <string.h>
#if !defined(_MSC_VER) /* no <strings.h> on MSVC; sdlop_msvc_compat.h provides the macros */
#if !defined(_MSC_VER) /* no <strings.h> on MSVC; sdlop_msvc_compat.h provides the macros */
#if !defined(_MSC_VER) /* MSVC has no <strings.h>; the build force-includes sdlop_msvc_compat.h */
#include <strings.h>
#endif
#endif
#endif

#ifdef __linux__
#include <linux/input.h>
#endif

void sdloP_push_input(SDL_Event *event)
{
    event->common.timestamp = SDL_GetTicksNS();
    SDLOP_PushInputEvent(event);
}

/* evdev reports a trigger as an unsigned control: the value arrives centred on
 * 0 where SDL's gamepad API wants 0..32767. Whether that is the right reading
 * depends on the *gamepad control* being driven, not on the source axis's code,
 * and the difference is not academic:
 *
 *   - Two transports (virtual and hidraw) set desc.identity_codes, where "axis
 *     N" is given code N. ABS_Z is 2 and ABS_RZ is 5, and on a six-axis pad
 *     those are the right stick's indices. Keying on the code squashed the
 *     right stick to 0..32767 -- it could not report negative at all -- and
 *     made the triggers disagree, because only index 5 happened to be ABS_RZ.
 *     A virtual pad's right trigger rested at half-pressed while the left sat
 *     at 0, which a game reads as "the user is holding it".
 *
 * The check is on the control and nothing else. There used to be a fallback
 * that also transformed when the *source axis* carried a genuine ABS_Z/ABS_RZ
 * code, on the theory that real evdev needs it. It cannot help and can only
 * hurt: a control that is a trigger is already caught by the check above
 * whatever its source code is, so the fallback was reachable only for a
 * NON-trigger control fed from a trigger axis -- precisely the case that must
 * not be transformed. Mapping a stick onto a trigger's axis
 * ("leftx:a<ABS_Z index>") squashed that stick into 0..32767, the same defect
 * as the fabricated-code case, just on a device where the codes are genuine.
 *
 * Returns `value` unchanged when the transform does not apply. The half-axis
 * case is deliberately excluded: a half already expresses "which side of
 * centre", and squashing the range on top of it makes a negative half
 * unrepresentable. */
static Sint16 sdloP_trigger_range_value(int gpad_axis, Sint16 value)
{
#ifdef __linux__
    if (gpad_axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || gpad_axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
        return (Sint16)((value + 32768) / 2);
    }
#else
    (void)gpad_axis;
#endif
    return value;
}

/* The value a gamepad axis should report, given the transform a stored mapping
 * asked for. Returns false when nothing drives that axis.
 *
 * "Nothing" covers both an unmapped slot and a slot the mapping deliberately
 * took away, so the getters and the event path agree on what is present. The
 * one case where the event path must not use this is the half-axis: an event
 * carries the new value only, and clamping happens there. */
bool sdloP_gamepad_axis_from_joystick(SDL_Joystick *j, int g, Sint16 *out, bool clamp_half)
{
    switch (j->gpad_axis_src[g].source) {
    case SDLOP_GP_SOURCE_BUTTON:
        {
            const int button = j->gpad_axis_src[g].from;
            if (button < 0 || button >= j->num_buttons) {
                return false;
            }
            *out = j->buttons[button] ? SDL_MAX_SINT16 : 0;
        }
        break;
    case SDLOP_GP_SOURCE_AXIS:
    default:
        {
            const int index = j->gpad_axis[g];
            if (index == 0xff || index >= j->num_axes) {
                return false;
            }
            /* Source space, not gamepad space: the range transform depends on
             * whether a half is in play, so it runs after the clamp below. */
            *out = j->axes[index];
        }
        break;
    }
    if (j->gpad_axis_src[g].invert) {
        if (j->gpad_axis_src[g].source == (Uint8)SDLOP_GP_SOURCE_BUTTON) {
            /* Already in output space, so a trigger has to complement rather
             * than negate -- same rule as the event path. */
            *out = sdloP_invert_axis_value(g, *out);
        } else {
            /* Source space: negation is applied before the range transform
             * below, which turns it back into the trigger's own range. */
            *out = (*out == SDL_MIN_SINT16) ? SDL_MAX_SINT16 : (Sint16)-*out;
        }
    }
    /* A half-axis control only sees one side of centre and sits at 0 on the
     * other, which is how a physical trigger reports. The event path has the
     * newest reading in hand and clamps there; this path recomputes from the
     * stored axes[] entry and must apply the same rule, or the getter and the
     * event would disagree about the same instant. */
    if (clamp_half) {
        const Uint8 half = j->gpad_axis_src[g].half;
        if (half == SDLOP_GP_HALF_POSITIVE && *out < 0) {
            *out = 0;
        } else if (half == SDLOP_GP_HALF_NEGATIVE && *out > 0) {
            *out = 0;
        } else if (half != (Uint8)SDLOP_GP_HALF_NONE) {
            /* The event path negates a negative half so it reads positive; the
             * getter stopped one step short of doing the same and returned the
             * raw -20000. Both must agree about the same instant. */
            *out = (*out == SDL_MIN_SINT16) ? SDL_MAX_SINT16 : (Sint16)((*out < 0) ? -*out : *out);
        }
    }
    /* Last, and only when no half claimed the axis: a half already says which
     * side of centre the control sees, and squashing the range afterwards would
     * put a clamped 0 back into the middle of it. */
    if (j->gpad_axis_src[g].half == (Uint8)SDLOP_GP_HALF_NONE &&
        j->gpad_axis_src[g].source == (Uint8)SDLOP_GP_SOURCE_AXIS) {
        *out = sdloP_trigger_range_value(g, *out);
    }
    return true;
}

/* Push the gamepad button events for every button a mapping bound to an *axis*
 * ("a:a1" is pressed while axis 1 is positive). Called from both the axis and
 * the button path, so it is edge-triggered: the queue does not drop an
 * unchanged push. */
static void sdloP_update_button_from_axes(SDL_Joystick *joystick)
{
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
        const int axis = joystick->gpad_button_src[b].from;
        bool pressed;

        if (joystick->gpad_button_src[b].source != (Uint8)SDLOP_GP_SOURCE_AXIS) {
            continue;
        }
        if (axis < 0 || axis >= joystick->num_axes) {
            continue;
        }
        pressed = joystick->axes[axis] > 0;
        if (joystick->gpad_button_edge[b] == pressed) {
            continue; /* unchanged: nothing to deliver */
        }
        joystick->gpad_button_edge[b] = pressed;
        {
            SDL_Event ev;
            SDL_zero(ev);
            ev.gbutton.type = pressed ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
            ev.gbutton.which = joystick->instance_id;
            ev.gbutton.button = (Uint8)b;
            ev.gbutton.down = pressed;
            sdloP_push_input(&ev);
        }
    }
}

/* Push the gamepad axis events for every axis a mapping bound to a *button*.
 * A digital source produces full deflection while held, which is what SDL3 does
 * for a trigger bit bound to `lefttrigger`. Called whenever a button moves. */
static void sdloP_update_axis_from_buttons(SDL_Joystick *joystick)
{
    for (int g = 0; g < SDL_GAMEPAD_AXIS_COUNT; ++g) {
        int button;
        Sint16 out;

        if (joystick->gpad_axis_src[g].source != (Uint8)SDLOP_GP_SOURCE_BUTTON) {
            continue;
        }
        button = joystick->gpad_axis_src[g].from;
        if (button < 0 || button >= joystick->num_buttons) {
            continue;
        }
        out = joystick->buttons[button] ? SDL_MAX_SINT16 : 0;
        if (joystick->gpad_axis_src[g].invert) {
            out = sdloP_invert_axis_value(g, out);
        }
        /* Edge-triggered. The comment here used to claim the queue drops an
         * unchanged push -- it does not, so a call from every button press and
         * every axis move meant one spurious motion per button-driven axis per
         * unrelated input. */
        if (joystick->gpad_axis_src[g].last_from_button == out) {
            continue;
        }
        joystick->gpad_axis_src[g].last_from_button = out;
        {
            SDL_Event ev;
            SDL_zero(ev);
            ev.gaxis.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
            ev.gaxis.which = joystick->instance_id;
            ev.gaxis.axis = (Uint8)g;
            ev.gaxis.value = out;
            sdloP_push_input(&ev);
        }
    }
}

void SDLOP_JoystickSendAxis(SDL_Joystick *joystick, Uint8 axis, Sint16 value)
{
    if (!SDLOP_JoystickValid(joystick) || !joystick->connected || axis >= joystick->num_axes) {
        return;
    }
    if (joystick->axes[axis] == value) {
        return;
    }
    joystick->axes[axis] = value;
    if (joystick_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.jaxis.type = SDL_EVENT_JOYSTICK_AXIS_MOTION;
        ev.jaxis.which = joystick->instance_id;
        ev.jaxis.axis = axis;
        ev.jaxis.value = value;
        sdloP_push_input(&ev);
    }
    if (joystick->is_gamepad && gamepad_events_enabled) {
        for (int g = 0; g < SDL_GAMEPAD_AXIS_COUNT; ++g) {
            Sint16 out;

            if (joystick->gpad_axis_src[g].source == (Uint8)SDLOP_GP_SOURCE_BUTTON) {
                continue; /* driven by a button, handled in SendButton */
            }
            if (joystick->gpad_axis[g] != axis) {
                continue;
            }
            out = value; /* source space; the range transform runs last */
            /* A mapping can add two things a 1:1 table cannot express: ~ for an
             * inverted axis, and a half-axis ("+leftx" on one control, "-leftx"
             * on another) so one physical axis drives two gamepad controls. */
            if (joystick->gpad_axis_src[g].invert) {
                out = (out == SDL_MIN_SINT16) ? SDL_MAX_SINT16 : (Sint16)-out;
            }
            if (joystick->gpad_axis_src[g].half == SDLOP_GP_HALF_POSITIVE && out < 0) {
                out = 0;
            } else if (joystick->gpad_axis_src[g].half == SDLOP_GP_HALF_NEGATIVE && out > 0) {
                out = 0;
            } else if (joystick->gpad_axis_src[g].half) {
                out = (out == SDL_MIN_SINT16) ? SDL_MAX_SINT16 : (Sint16)(out < 0 ? -out : out);
            }
            /* Same rule and same order as the getter: a half owns the axis, so
             * the evdev range transform only applies when no half is set. */
            if (joystick->gpad_axis_src[g].half == (Uint8)SDLOP_GP_HALF_NONE) {
                out = sdloP_trigger_range_value(g, out);
            }
            /* `out` above is the newest reading; the getter recomputes from the
             * stored axes[] entry, which SendAxis has already updated, so the
             * two agree. */
            {
                SDL_Event ev;
                SDL_zero(ev);
                ev.gaxis.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
                ev.gaxis.which = joystick->instance_id;
                ev.gaxis.axis = (Uint8)g;
                ev.gaxis.value = out;
                sdloP_push_input(&ev);
            }
        }
        /* Buttons a mapping bound to an *axis* ("dpup:a2", "a:a1"): the press
         * is derived from the axis value, and this is where an axis moves.
         * SendButton could not deliver these: it skipped every non-button
         * entry, so the binding answered SDL_GetGamepadButton() and stayed
         * silent. */
        sdloP_update_button_from_axes(joystick);
        /* And the mirror case: axes a mapping bound to a *button*. */
        sdloP_update_axis_from_buttons(joystick);
    }
}

SDLop_JoystickSensorInfo *SDLOP_JoystickSensor(SDL_Joystick *joystick, SDL_SensorType type)
{
    if (!SDLOP_JoystickValid(joystick)) {
        return NULL;
    }
    for (int i = 0; i < joystick->num_sensors; ++i) {
        if (joystick->sensors[i].type == type) {
            return &joystick->sensors[i];
        }
    }
    return NULL;
}

void SDLOP_JoystickAddTouchpad(SDL_Joystick *joystick, int num_fingers)
{
    SDLop_JoystickTouchpad *pads;

    if (!SDLOP_JoystickValid(joystick) || num_fingers <= 0) {
        return;
    }
    pads = (SDLop_JoystickTouchpad *)SDL_realloc(
        joystick->touchpads, (size_t)(joystick->num_touchpads + 1) * sizeof(*pads));
    if (!pads) {
        return; /* out of memory: the device simply reports no touchpad */
    }
    joystick->touchpads = pads;
    SDL_zero(pads[joystick->num_touchpads]);
    pads[joystick->num_touchpads].num_fingers = num_fingers;
    pads[joystick->num_touchpads].fingers =
        (struct SDLop_TouchpadFinger *)SDL_calloc((size_t)num_fingers,
                                                  sizeof(struct SDLop_TouchpadFinger));
    if (!pads[joystick->num_touchpads].fingers) {
        return;
    }
    ++joystick->num_touchpads;
}

void SDLOP_JoystickSendTouchpadFinger(SDL_Joystick *joystick, int touchpad, int finger,
                                      bool down, float x, float y, float pressure)
{
    SDLop_JoystickTouchpad *pad;
    struct SDLop_TouchpadFinger *f;
    SDL_EventType type;

    if (!SDLOP_JoystickValid(joystick) || !joystick->connected) {
        return;
    }
    if (touchpad < 0 || touchpad >= joystick->num_touchpads || !joystick->touchpads) {
        return;
    }
    pad = &joystick->touchpads[touchpad];
    if (finger < 0 || finger >= pad->num_fingers || !pad->fingers) {
        return;
    }
    f = &pad->fingers[finger];
    if (f->down == down && (!down || (f->x == x && f->y == y && f->pressure == pressure))) {
        return; /* nothing changed, so nothing is delivered */
    }

    /* Three distinct events: a finger arriving, a finger that was already down
     * moving, and a finger lifting. SDL numbers them DOWN, MOTION, UP in that
     * order, so they cannot be derived from `down` by arithmetic. */
    if (down && !f->down) {
        type = SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN;
    } else if (down) {
        type = SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION;
    } else { /* !down && f->down */
        type = SDL_EVENT_GAMEPAD_TOUCHPAD_UP;
    }

    f->down = down;
    f->x = x;
    f->y = y;
    f->pressure = pressure;
    /* SDL reports touchpad input as gamepad events only: there is no
     * SDL_EVENT_JOYSTICK_TOUCHPAD*, touchpads belong to the gamepad API. */
    if (joystick->is_gamepad && gamepad_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.gtouchpad.type = type;
        ev.gtouchpad.which = joystick->instance_id;
        ev.gtouchpad.touchpad = (Sint8)touchpad;
        ev.gtouchpad.finger = (Sint8)finger;
        ev.gtouchpad.x = x;
        ev.gtouchpad.y = y;
        ev.gtouchpad.pressure = pressure;
        sdloP_push_input(&ev);
    }
}

int SDLOP_JoystickNumTouchpads(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_touchpads : 0;
}

int SDLOP_JoystickNumTouchpadFingers(SDL_Joystick *joystick, int touchpad)
{
    if (!SDLOP_JoystickValid(joystick) || touchpad < 0 || touchpad >= joystick->num_touchpads || !joystick->touchpads) {
        return 0;
    }
    return joystick->touchpads[touchpad].num_fingers;
}

bool SDLOP_JoystickTouchpadFinger(SDL_Joystick *joystick, int touchpad, int finger,
                                  bool *down, float *x, float *y, float *pressure)
{
    SDLop_JoystickTouchpad *pad;

    if (!SDLOP_JoystickValid(joystick) || touchpad < 0 || touchpad >= joystick->num_touchpads || !joystick->touchpads) {
        return SDL_SetError("Joystick has no touchpad %d", touchpad);
    }
    pad = &joystick->touchpads[touchpad];
    if (finger < 0 || finger >= pad->num_fingers || !pad->fingers) {
        return SDL_InvalidParamError("finger");
    }
    if (down) *down = pad->fingers[finger].down;
    if (x) *x = pad->fingers[finger].x;
    if (y) *y = pad->fingers[finger].y;
    if (pressure) *pressure = pad->fingers[finger].pressure;
    return true;
}

SDLop_JoystickSensorInfo *SDLOP_JoystickAddSensor(SDL_Joystick *joystick, SDL_SensorType type, float rate)
{
    SDLop_JoystickSensorInfo *sensors;
    SDLop_JoystickSensorInfo *existing;

    if (!SDLOP_JoystickValid(joystick) || type == SDL_SENSOR_UNKNOWN) {
        return NULL;
    }
    /* Announcing the same sensor twice would double every event, so the second
     * announcement only updates the rate. */
    existing = SDLOP_JoystickSensor(joystick, type);
    if (existing) {
        existing->rate = rate;
        return existing;
    }
    sensors = (SDLop_JoystickSensorInfo *)SDL_realloc(
        joystick->sensors, (size_t)(joystick->num_sensors + 1) * sizeof(*sensors));
    if (!sensors) {
        return NULL; /* out of memory: the device simply has no sensors */
    }
    joystick->sensors = sensors;
    SDL_zero(joystick->sensors[joystick->num_sensors]);
    joystick->sensors[joystick->num_sensors].type = type;
    joystick->sensors[joystick->num_sensors].rate = rate;
    joystick->num_sensors++;
    /* Returned so a caller that wants to fill in the axis codes does not have
     * to index the array itself: one that reallocates (or refuses) leaves the
     * caller's index pointing past the end, and one that matches an existing
     * sensor leaves it pointing at a different type. */
    return &joystick->sensors[joystick->num_sensors - 1];
}

void SDLOP_JoystickSendSensor(SDL_Joystick *joystick, SDL_SensorType type,
                              Uint64 sensor_timestamp, const float *data, int num_values)
{
    SDLop_JoystickSensorInfo *sensor;
    int n;

    if (!SDLOP_JoystickValid(joystick) || !joystick->connected || !data) {
        return;
    }
    sensor = SDLOP_JoystickSensor(joystick, type);
    if (!sensor) {
        return; /* the device never announced this sensor */
    }
    /* SDL3 stores samples whether or not they are enabled, and only gates the
     * event on the flag (SDL_joystick.c:3847-3884). Same here: a caller that
     * enables a sensor later still sees the latest reading immediately. */
    n = num_values < (int)SDL_arraysize(sensor->data) ? num_values : (int)SDL_arraysize(sensor->data);
    if (n <= 0) {
        return;
    }
    SDL_memcpy(sensor->data, data, (size_t)n * sizeof(*data));
    sensor->have_data = true;
    sensor->last_timestamp = sensor_timestamp;

    if (sensor->enabled && gamepad_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.gsensor.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
        ev.gsensor.which = joystick->instance_id;
        ev.gsensor.sensor = type;
        ev.gsensor.sensor_timestamp = sensor_timestamp;
        for (int i = 0; i < n; ++i) {
            ev.gsensor.data[i] = data[i];
        }
        sdloP_push_input(&ev);
    }
}

void SDLOP_JoystickSetRumbleSupport(SDL_Joystick *joystick, bool has_rumble, bool has_trigger_rumble)
{
    if (!SDLOP_JoystickValid(joystick)) {
        return;
    }
    joystick->has_rumble = has_rumble;
    joystick->has_trigger_rumble = has_trigger_rumble;
}

/* Force feedback is driven by the driver: it owns the effect handle and the
 * device fd. Without one there is nothing to talk to. */
bool SDLOP_JoystickRumble(SDL_Joystick *joystick, Uint16 low_frequency, Uint16 high_frequency, Uint32 duration_ms)
{
    if (!SDLOP_JoystickValid(joystick) || !joystick->connected) {
        return false;
    }
    if (joystick->virtual_device && joystick->virtual_state && joystick->virtual_state->desc.Rumble) {
        return joystick->virtual_state->desc.Rumble(joystick->virtual_state->desc.userdata,
                                                    low_frequency, high_frequency);
    }
    /* A backend that supplied its own transport wins over the global evdev one,
     * because for its devices the evdev one would write to a node this backend
     * has already closed. */
    if (joystick->device_rumble) {
        return joystick->device_rumble(joystick, low_frequency, high_frequency, duration_ms);
    }
    if (!joystick->has_rumble || !sdlop_joystick_rumble_impl) {
        return SDL_Unsupported();
    }
    return sdlop_joystick_rumble_impl(joystick, low_frequency, high_frequency, duration_ms);
}

bool SDLOP_JoystickRumbleTriggers(SDL_Joystick *joystick, Uint16 left, Uint16 right, Uint32 duration_ms)
{
    if (!SDLOP_JoystickValid(joystick) || !joystick->connected) {
        return false;
    }
    if (joystick->virtual_device && joystick->virtual_state && joystick->virtual_state->desc.RumbleTriggers) {
        return joystick->virtual_state->desc.RumbleTriggers(joystick->virtual_state->desc.userdata,
                                                            left, right);
    }
    if (!joystick->has_trigger_rumble || !sdlop_joystick_rumble_triggers_impl) {
        return SDL_Unsupported();
    }
    return sdlop_joystick_rumble_triggers_impl(joystick, left, right, duration_ms);
}

bool SDLOP_JoystickSetLED(SDL_Joystick *joystick, Uint8 red, Uint8 green, Uint8 blue)
{
    if (!SDLOP_JoystickValid(joystick) || !joystick->connected) {
        return false;
    }
    if (joystick->virtual_device && joystick->virtual_state && joystick->virtual_state->desc.SetLED) {
        return joystick->virtual_state->desc.SetLED(joystick->virtual_state->desc.userdata,
                                                    red, green, blue);
    }
    if (joystick->device_led) {
        return joystick->device_led(joystick, red, green, blue);
    }
    /* No evdev path reaches a lightbar: the kernel exposes it only through the
     * raw HID stream (see issue #22). */
    return SDL_Unsupported();
}

bool SDLOP_JoystickSendEffect(SDL_Joystick *joystick, const void *data, int size)
{
    if (!SDLOP_JoystickValid(joystick) || !joystick->connected) {
        return false;
    }
    if (joystick->virtual_device && joystick->virtual_state && joystick->virtual_state->desc.SendEffect) {
        return joystick->virtual_state->desc.SendEffect(joystick->virtual_state->desc.userdata,
                                                        data, size);
    }
    if (joystick->device_effect) {
        return joystick->device_effect(joystick, data, size);
    }
    return SDL_Unsupported();
}

void SDLOP_JoystickSetRumbleDevice(SDL_Joystick *joystick, SDLop_JoystickRumbleFn rumble,
                                   SDLop_JoystickLEDFn led, SDLop_JoystickEffectFn effect)
{
    if (!SDLOP_JoystickValid(joystick)) {
        return;
    }
    joystick->device_rumble = rumble;
    joystick->device_led = led;
    joystick->device_effect = effect;
}

bool SDLOP_JoystickHasDeviceRumble(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) && joystick->device_rumble != NULL;
}

void SDLOP_JoystickSendButton(SDL_Joystick *joystick, Uint8 button, bool down)
{
    if (!SDLOP_JoystickValid(joystick) || !joystick->connected || button >= joystick->num_buttons) {
        return;
    }
    if (joystick->buttons[button] == down) {
        return;
    }
    joystick->buttons[button] = down;
    if (joystick_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.jbutton.type = down ? SDL_EVENT_JOYSTICK_BUTTON_DOWN : SDL_EVENT_JOYSTICK_BUTTON_UP;
        ev.jbutton.which = joystick->instance_id;
        ev.jbutton.button = button;
        ev.jbutton.down = down;
        sdloP_push_input(&ev);
    }
    if (joystick->is_gamepad && gamepad_events_enabled) {
        for (int g = 0; g < SDL_GAMEPAD_BUTTON_COUNT; ++g) {
            if (joystick->gpad_button_src[g].source != (Uint8)SDLOP_GP_SOURCE_BUTTON) {
                continue; /* from an axis or a hat; those paths send it */
            }
            if (joystick->gpad_button[g] == button) {
                SDL_Event ev;
                SDL_zero(ev);
                ev.gbutton.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
                ev.gbutton.which = joystick->instance_id;
                ev.gbutton.button = (Uint8)g;
                ev.gbutton.down = down;
                sdloP_push_input(&ev);
            }
        }
        /* An axis bound to a button: press past the centre. */
        sdloP_update_button_from_axes(joystick);
        /* And an axis a mapping bound to a button, which sends an axis event. */
        sdloP_update_axis_from_buttons(joystick);
    }
}

void SDLOP_JoystickSendHat(SDL_Joystick *joystick, Uint8 hat, Uint8 value)
{
    if (!SDLOP_JoystickValid(joystick) || !joystick->connected || hat >= joystick->num_hats) {
        return;
    }
    Uint8 old = joystick->hats[hat];
    if (old == value) {
        return;
    }
    joystick->hats[hat] = value;
    if (joystick_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.jhat.type = SDL_EVENT_JOYSTICK_HAT_MOTION;
        ev.jhat.which = joystick->instance_id;
        ev.jhat.hat = hat;
        ev.jhat.value = value;
        sdloP_push_input(&ev);
    }
    if (joystick->is_gamepad && gamepad_events_enabled && hat == (Uint8)joystick->gpad_hat) {
        static const struct { Uint8 bit; SDL_GamepadButton button; } dpad[] = {
            { SDL_HAT_UP, SDL_GAMEPAD_BUTTON_DPAD_UP },
            { SDL_HAT_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN },
            { SDL_HAT_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT },
            { SDL_HAT_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT },
        };
        for (size_t i = 0; i < SDL_arraysize(dpad); ++i) {
            /* An explicit binding for this direction (dpup:h0.4, dpup:a2, ...)
             * wins over the built-in table here; sending both would deliver
             * the button twice, and from two different directions. */
            if (joystick->gpad_button_src[dpad[i].button].source != (Uint8)SDLOP_GP_SOURCE_BUTTON ||
                joystick->gpad_button[dpad[i].button] != 0xff) {
                continue;
            }
            if ((old ^ value) & dpad[i].bit) {
                bool down = (value & dpad[i].bit) != 0;
                SDL_Event ev;
                SDL_zero(ev);
                ev.gbutton.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
                ev.gbutton.which = joystick->instance_id;
                ev.gbutton.button = dpad[i].button;
                ev.gbutton.down = down;
                sdloP_push_input(&ev);
            }
        }
    }
    /* Buttons a mapping bound to a *hat* ("dpup:h0.4"): one hat bit is one
     * button. The loop above covers only the four directions of the default
     * hat, so an explicit binding like this one answered SDL_GetGamepadButton()
     * correctly while emitting nothing. */
    if (joystick->is_gamepad && gamepad_events_enabled) {
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
            int bit;
            bool down;

            if (joystick->gpad_button_src[b].source != (Uint8)SDLOP_GP_SOURCE_HAT) {
                continue;
            }
            if (joystick->gpad_button_src[b].from != hat) {
                continue;
            }
            bit = joystick->gpad_button_src[b].mask;
            if (!((old ^ value) & bit)) {
                continue;
            }
            down = (value & bit) != 0;
            {
                SDL_Event ev;
                SDL_zero(ev);
                ev.gbutton.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
                ev.gbutton.which = joystick->instance_id;
                ev.gbutton.button = (Uint8)b;
                ev.gbutton.down = down;
                sdloP_push_input(&ev);
            }
        }
    }
}

void SDLOP_JoystickSendDeviceEvent(SDL_Joystick *joystick, SDL_EventType type)
{
    if (!SDLOP_JoystickValid(joystick)) {
        return;
    }
    SDL_Event ev;
    SDL_zero(ev);
    if (type == SDL_EVENT_JOYSTICK_ADDED || type == SDL_EVENT_JOYSTICK_REMOVED ||
        type == SDL_EVENT_JOYSTICK_UPDATE_COMPLETE) {
        ev.jdevice.type = type;
        ev.jdevice.which = joystick->instance_id;
    } else {
        ev.gdevice.type = type;
        ev.gdevice.which = joystick->instance_id;
    }
    sdloP_push_input(&ev);
}

int SDLOP_JoystickAxisIndex(SDL_Joystick *joystick, Uint16 code)
{
    if (!SDLOP_JoystickValid(joystick)) {
        return -1;
    }
    for (int i = 0; i < joystick->num_axes; ++i) {
        if (joystick->axis_codes[i] == code) {
            return i;
        }
    }
    return -1;
}

int SDLOP_JoystickButtonIndex(SDL_Joystick *joystick, Uint16 code)
{
    if (!SDLOP_JoystickValid(joystick)) {
        return -1;
    }
    for (int i = 0; i < joystick->num_buttons; ++i) {
        if (joystick->button_codes[i] == code) {
            return i;
        }
    }
    return -1;
}

int SDLOP_JoystickHatIndex(SDL_Joystick *joystick, Uint16 code, bool *is_x)
{
    if (!SDLOP_JoystickValid(joystick)) {
        return -1;
    }
    for (int i = 0; i < joystick->num_hats; ++i) {
        if (joystick->hats_info[i].xcode == code) {
            if (is_x) *is_x = true;
            return i;
        }
        if (joystick->hats_info[i].ycode == code) {
            if (is_x) *is_x = false;
            return i;
        }
    }
    return -1;
}

bool sdloP_bad_joystick(SDL_Joystick *joystick)
{
    if (!SDLOP_JoystickValid(joystick)) {
        SDL_InvalidParamError("joystick");
        return true;
    }
    return false;
}

bool sdloP_bad_gamepad(SDL_Gamepad *gamepad)
{
    if (!SDLOP_GamepadValid(gamepad)) {
        SDL_InvalidParamError("gamepad");
        return true;
    }
    return false;
}

SDL_Joystick *sdloP_gamepad_joystick(SDL_JoystickID instance_id);

char *SDLOP_GamepadMappingString(SDL_Joystick *joystick)
{
    static const char *axis_names[SDL_GAMEPAD_AXIS_COUNT] = {
        "leftx", "lefty", "rightx", "righty", "lefttrigger", "righttrigger"
    };
    static const char *button_names[SDL_GAMEPAD_BUTTON_COUNT] = {
        "a", "b", "x", "y", "back", "guide", "start", "leftstick", "rightstick",
        "leftshoulder", "rightshoulder", "dpup", "dpdown", "dpleft", "dpright",
        "misc1", "rightpaddle1", "leftpaddle1", "rightpaddle2", "leftpaddle2",
        "touchpad", "misc2", "misc3", "misc4", "misc5", "misc6"
    };
    char guid[64];
    SDL_GUIDToString(joystick->guid, guid, sizeof(guid));

    char mapping[1024];
    size_t pos = (size_t)SDL_snprintf(mapping, sizeof(mapping), "%s,SDLop Generic Gamepad", guid);
    int n;
    for (int g = 0; g < SDL_GAMEPAD_AXIS_COUNT && pos + 1 < sizeof(mapping); ++g) {
        int index = joystick->gpad_axis[g];
        if (index == 0xff) continue;
        n = SDL_snprintf(mapping + pos, sizeof(mapping) - pos, ",%s:a%d", axis_names[g], index);
        if (n < 0 || (size_t)n >= sizeof(mapping) - pos) break;
        pos += (size_t)n;
    }
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && pos + 1 < sizeof(mapping); ++b) {
        int index = joystick->gpad_button[b];
        if (index == 0xff || b >= SDL_GAMEPAD_BUTTON_DPAD_UP) continue; /* hats below */
        n = SDL_snprintf(mapping + pos, sizeof(mapping) - pos, ",%s:b%d", button_names[b], index);
        if (n < 0 || (size_t)n >= sizeof(mapping) - pos) break;
        pos += (size_t)n;
    }
    if (joystick->gpad_hat >= 0 && pos + 1 < sizeof(mapping)) {
        static const struct { const char *name; Uint8 bit; } dpad[] = {
            { "dpup", SDL_HAT_UP }, { "dpdown", SDL_HAT_DOWN },
            { "dpleft", SDL_HAT_LEFT }, { "dpright", SDL_HAT_RIGHT }
        };
        for (size_t i = 0; i < SDL_arraysize(dpad) && pos + 1 < sizeof(mapping); ++i) {
            n = SDL_snprintf(mapping + pos, sizeof(mapping) - pos, ",%s:h%d.%u",
                             dpad[i].name, joystick->gpad_hat, (unsigned)dpad[i].bit);
            if (n < 0 || (size_t)n >= sizeof(mapping) - pos) break;
            pos += (size_t)n;
        }
    }
    if (pos + 1 < sizeof(mapping)) {
        SDL_snprintf(mapping + pos, sizeof(mapping) - pos, ",platform:Linux");
    }
    return SDL_strdup(mapping);
}
