/*
  SDLop - joystick and gamepad API backed by Linux evdev devices.

  Applications built against stock SDL3 call the joystick / gamepad API
  unconditionally (Dear ImGui's SDL3 backend polls SDL_GetGamepads() every
  frame), so the whole API is exported. On Linux SDLop enumerates physical
  joysticks through evdev, reports axis/button/hat state and device events,
  and exposes standard gamepads through a generic evdev mapping. On other
  platforms it keeps the same "no device attached" behaviour as before.

  The string tables and face-style labels are from SDL 3.4.20
  (src/joystick/SDL_gamepad.c), (C) Sam Lantinga, zlib license.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define SDL_MAIN_NOIMPL

#include "internal/sdlop_internal.h"
#include "internal/sdlop_joystick_internal.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_joystick.h>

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

/* ------------------------------------------------------------------ */
/* Shared helpers                                                      */
/* ------------------------------------------------------------------ */

/* recursive like stock's joystick lock; the platform layer's static mutex is
 * recursive on every platform and initialises itself on first use (the
 * PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP trick is glibc-only) */
/* Recursive on purpose: SDL_OpenHapticFromJoystick() holds this lock and
 * calls SDL_IsJoystickHaptic(), which takes it again (the same nesting SDL3
 * relies on). A non-recursive mutex deadlocks there - which is exactly what
 * SDLOP_STATIC_MUTEX expands to on POSIX, so this one keeps its own
 * recursive initializer instead. */
static SDLOP_MUTEX_T joystick_lock;
static SDLOP_ONCE_T joystick_lock_once = SDLOP_ONCE_INIT;

static void joystick_lock_init(void)
{
    SDLOP_MUTEX_INIT_RECURSIVE(&joystick_lock);
}
 bool SDLOP_joystick_events_enabled = true;
bool SDLOP_gamepad_events_enabled = true;

/* With no device there is no valid instance ID. Lookups and per-ID queries
 * (*ForID, *FromID, *FromPlayerIndex) just return the neutral value and
 * leave the error state alone, so an app that checks SDL_GetError() after a
 * "no controllers" query sees nothing. Only real operations (open, set
 * mapping) fail with an error. */
static bool no_joystick(SDL_JoystickID instance_id)
{
    if (instance_id == 0) {
        return SDL_InvalidParamError("instance_id");
    }
    return SDL_SetError("Joystick %" SDL_PRIu32 " not found", instance_id);
}

 bool SDLOP_no_gamepad(SDL_JoystickID instance_id)
{
    if (instance_id == 0) {
        return SDL_InvalidParamError("instance_id");
    }
    return SDL_SetError("Gamepad %" SDL_PRIu32 " not found", instance_id);
}

 SDL_GUID SDLOP_zero_guid(void)
{
    SDL_GUID guid;
    memset(&guid, 0, sizeof(guid));
    return guid;
}

/* ------------------------------------------------------------------ */
/* Joystick                                                            */
/* ------------------------------------------------------------------ */

void SDL_LockJoysticks(void)
{
    SDLOP_ONCE(&joystick_lock_once, joystick_lock_init);
    SDLOP_MUTEX_LOCK(&joystick_lock);
}

void SDL_UnlockJoysticks(void)
{
    SDLOP_ONCE(&joystick_lock_once, joystick_lock_init);
    SDLOP_MUTEX_UNLOCK(&joystick_lock);
}

bool SDL_HasJoystick(void)
{
    SDL_LockJoysticks();
    bool found = false;
    for (SDL_Joystick *j = SDLOP_joysticks; j; j = j->next) {
        if (j->connected) {
            found = true;
            break;
        }
    }
    SDL_UnlockJoysticks();
    return found;
}

SDL_JoystickID *SDL_GetJoysticks(int *count)
{
    SDL_LockJoysticks();
    int n = 0;
    for (SDL_Joystick *j = SDLOP_joysticks; j; j = j->next) {
        if (j->connected) ++n;
    }
    SDL_JoystickID *ids = (SDL_JoystickID *)SDL_calloc((size_t)n + 1, sizeof(SDL_JoystickID));
    if (!ids) {
        SDL_OutOfMemory();
        if (count) *count = 0;
    } else {
        int i = 0;
        for (SDL_Joystick *j = SDLOP_joysticks; j; j = j->next) {
            if (j->connected) ids[i++] = j->instance_id;
        }
        if (count) *count = n;
    }
    SDL_UnlockJoysticks();
    return ids;
}

const char *SDL_GetJoystickNameForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j ? j->name : NULL;
}

const char *SDL_GetJoystickPathForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j ? j->path : NULL;
}

int SDL_GetJoystickPlayerIndexForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j ? j->player_index : -1;
}

SDL_GUID SDL_GetJoystickGUIDForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j ? j->guid : SDLOP_zero_guid();
}

Uint16 SDL_GetJoystickVendorForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j ? j->vendor : 0;
}

Uint16 SDL_GetJoystickProductForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j ? j->product : 0;
}

Uint16 SDL_GetJoystickProductVersionForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j ? j->version : 0;
}

SDL_JoystickType SDL_GetJoystickTypeForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j ? j->type : SDL_JOYSTICK_TYPE_UNKNOWN;
}

SDL_Joystick *SDL_OpenJoystick(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    if (!j || !j->connected) {
        no_joystick(instance_id);
        return NULL;
    }
    ++j->ref_count;
    return j;
}

SDL_Joystick *SDL_GetJoystickFromID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return (j && j->connected) ? j : NULL;
}

SDL_Joystick *SDL_GetJoystickFromPlayerIndex(int player_index)
{
    if (player_index < 0) return NULL;
    for (SDL_Joystick *j = SDLOP_joysticks; j; j = j->next) {
        if (j->connected && j->player_index == player_index) return j;
    }
    return NULL;
}

/* How many virtual devices SDL_UpdateJoysticks() will service per call. A
 * fixed bound keeps that function allocation-free; virtual devices are
 * application-created, so a handful is the realistic case. */
#define SDLOP_MAX_PENDING_UPDATES 32

void SDLOP_free_virtual_state(SDLop_VirtualJoystickState *vs)
{
    if (!vs) {
        return;
    }
    /* pad_state can be NULL when allocation failed part-way through, so the
     * loop has to be guarded by the pointer and not just by the count. */
    for (int t = 0; vs->pad_state && t < vs->num_touchpads; ++t) {
        SDL_free(vs->pad_state[t].fingers);
    }
    SDL_free(vs->pad_state);
    SDL_free(vs->touchpads);
    SDL_free(vs->sensor_descs);
    SDL_free(vs);
}

SDL_JoystickID SDL_AttachVirtualJoystick(const SDL_VirtualJoystickDesc *desc)
{
    SDLop_JoystickDeviceDesc d;
    SDLop_VirtualJoystickState *vs;
    SDL_Joystick *joystick;

    if (!desc) {
        return SDL_InvalidParamError("desc"), 0;
    }
    /* Mirrors SDL3 exactly: `version` is sizeof() the caller's struct, so
     * anything smaller than this build's struct was built against an older
     * layout and cannot be read safely. Anything at least that large is
     * accepted, which is what lets a newer header's caller still work. */
    if (desc->version < sizeof(*desc)) {
        return SDL_SetError("Invalid desc, should be initialized with SDL_INIT_INTERFACE()"), 0;
    }
    /* The gamepad mapping is stored as byte indices (gpad_axis[], gpad_button[]
     * in struct SDL_Joystick), so an element beyond 255 cannot be named and
     * two gamepad axes would end up pointing at one physical axis. An earlier
     * version of this checked `naxes > 0xFFFF`, which is always false because
     * naxes is a Uint16 -- dead code that let a 300-axis device alias axis 256
     * onto LEFTX. */
    if (desc->naxes > 256 || desc->nbuttons > 256) {
        return SDL_SetError("Virtual joystick is limited to 256 axes and 256 buttons"), 0;
    }

    vs = (SDLop_VirtualJoystickState *)SDL_calloc(1, sizeof(*vs));
    if (!vs) {
        return SDL_OutOfMemory(), 0;
    }
    vs->desc = *desc;
    vs->desc.name = NULL;         /* copied into the joystick instead */
    vs->desc.touchpads = NULL;
    vs->desc.sensors = NULL;

    if (desc->ntouchpads > 0) {
        if (!desc->touchpads) {
            SDLOP_free_virtual_state(vs);
            return SDL_SetError("Virtual joystick has %u touchpads but no descriptions",
                                (unsigned)desc->ntouchpads), 0;
        }
        vs->touchpads = (SDL_VirtualJoystickTouchpadDesc *)SDL_calloc(
            desc->ntouchpads, sizeof(*vs->touchpads));
        vs->pad_state = (SDLop_JoystickTouchpad *)SDL_calloc(
            desc->ntouchpads, sizeof(*vs->pad_state));
        if (!vs->touchpads || !vs->pad_state) {
            SDLOP_free_virtual_state(vs);
            return SDL_OutOfMemory(), 0;
        }
        SDL_memcpy(vs->touchpads, desc->touchpads,
                   (size_t)desc->ntouchpads * sizeof(*vs->touchpads));
        vs->num_touchpads = desc->ntouchpads;
        for (int t = 0; t < desc->ntouchpads; ++t) {
            vs->pad_state[t].num_fingers = vs->touchpads[t].nfingers;
            if (vs->touchpads[t].nfingers > 0) {
                vs->pad_state[t].fingers = (struct SDLop_TouchpadFinger *)SDL_calloc(
                    vs->touchpads[t].nfingers, sizeof(struct SDLop_TouchpadFinger));
                if (!vs->pad_state[t].fingers) {
                    SDLOP_free_virtual_state(vs);
                    return SDL_OutOfMemory(), 0;
                }
            }
        }
    }

    if (desc->nsensors > 0) {
        if (!desc->sensors) {
            SDLOP_free_virtual_state(vs);
            return SDL_SetError("Virtual joystick has %u sensors but no descriptions",
                                (unsigned)desc->nsensors), 0;
        }
        vs->sensor_descs = (SDL_VirtualJoystickSensorDesc *)SDL_calloc(
            desc->nsensors, sizeof(*vs->sensor_descs));
        if (!vs->sensor_descs) {
            SDLOP_free_virtual_state(vs);
            return SDL_OutOfMemory(), 0;
        }
        SDL_memcpy(vs->sensor_descs, desc->sensors,
                   (size_t)desc->nsensors * sizeof(*vs->sensor_descs));
    }

    /* Build the device description the core already understands, so a virtual
     * joystick goes through exactly the same add path as an evdev one. */
    SDL_zero(d);
    d.name = desc->name ? desc->name : "Virtual Joystick";
    d.type = (SDL_JoystickType)desc->type;
    d.vendor = desc->vendor_id;
    d.product = desc->product_id;
    d.version = 0;
    d.num_axes = (int)desc->naxes;
    d.num_buttons = (int)desc->nbuttons;
    d.num_hats = (int)desc->nhats;
    /* A virtual device is a gamepad when the caller says so; SDL decides from
     * desc->type, and SDL_JOYSTICK_TYPE_GAMEPAD is the usual answer. */
    d.is_gamepad = (desc->type == SDL_JOYSTICK_TYPE_GAMEPAD);
    d.identity_codes = true;
    d.gamepad_type = d.is_gamepad ? SDL_GAMEPAD_TYPE_STANDARD : SDL_GAMEPAD_TYPE_UNKNOWN;

    /* Tell the add path which gamepad elements are real. This has to happen
     * while the description is being built, because the gamepad mapping is
     * derived inside the add and an axis that is still unmapped at that point
     * would never deliver gamepad events. */
    joystick = SDLOP_JoystickAddDevice(&d, NULL);
    if (!joystick) {
        SDLOP_free_virtual_state(vs);
        return 0;
    }
    joystick->virtual_state = vs;
    joystick->virtual_device = true;

    /* The masks are defaults, not the last word. A virtual device's axes and
     * buttons are numbered by the caller -- axis n is SDL_GAMEPAD_AXIS n -- so
     * the mask says which of them are real, which is the answer for a device
     * with no device node and therefore no evdev codes to map from.
     *
     * The add above already ran SDLOP_apply_stored_mapping(), because an app is
     * allowed to register a mapping for the GUID before attaching. That mapping
     * is the more specific statement of intent, so the mask only fills the
     * controls the mapping left alone; writing the mask over the whole table
     * would make SDL_AddGamepadMapping a no-op for every virtual device, which
     * is the opposite of what the stored mapping is for. */
    if (d.is_gamepad) {
        SDLop_GamepadMapping *m = SDLOP_GamepadMappingForGUID(joystick->guid);
        for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
            /* Bit 31 of a Uint32 mask would shift into undefined territory for
             * a >= 32, but SDL_GAMEPAD_AXIS_COUNT is 6, so this stays in range;
             * the cast is guarded anyway so the invariant is explicit. */
            bool present = a < 32 && a < joystick->num_axes && (desc->axis_mask & (1u << a)) != 0;
            if (m && SDLOP_GamepadMappingLookup(m, true, a, NULL, NULL, NULL, NULL, NULL)) {
                continue;
            }
            joystick->gpad_axis[a] = present ? (Uint8)a : 0xff;
        }
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
            bool present = b < 32 && b < joystick->num_buttons && (desc->button_mask & (1u << b)) != 0;
            if (m && SDLOP_GamepadMappingLookup(m, false, b, NULL, NULL, NULL, NULL, NULL)) {
                continue;
            }
            joystick->gpad_button[b] = present ? (Uint8)b : 0xff;
        }
    }

    if (desc->Rumble || desc->RumbleTriggers) {
        SDLOP_JoystickSetRumbleSupport(joystick, desc->Rumble != NULL,
                                       desc->RumbleTriggers != NULL);
    }
    /* Balls have no storage of their own (relative motion), but the count has
     * to be right for SDL_GetNumJoystickBalls() and for validating ball index. */
    joystick->num_balls = (int)desc->nballs;

    /* Sensors and touchpads are announced before the ADDED event is delivered,
     * so a handler reacting to the add can already query them. The add above
     * already published the event, so announce first where it matters by
     * re-publishing; instead, announce here and accept that the add handler
     * sees an empty list -- the same ordering evdev has, because evdev learns
     * its axes only after opening the device. */
    for (int i = 0; i < desc->nsensors; ++i) {
        SDLOP_JoystickAddSensor(joystick, vs->sensor_descs[i].type, vs->sensor_descs[i].rate);
    }
    for (int t = 0; t < desc->ntouchpads; ++t) {
        SDLOP_JoystickAddTouchpad(joystick, vs->touchpads[t].nfingers);
    }

    return joystick->instance_id;
}

bool SDL_DetachVirtualJoystick(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    if (!j) {
        return no_joystick(instance_id);
    }
    if (!j->virtual_device) {
        return SDL_SetError("Joystick %" SDL_PRIu32 " is not virtual", instance_id);
    }
    /* Detach the caller's state *before* removing the device. RemoveDevice
     * frees the joystick outright when nobody holds a handle to it, so reading
     * j->virtual_state afterwards would be a use-after-free -- which is exactly
     * what an earlier version of this did. Taking the pointer out first means
     * the cleanup works whether or not the joystick survives, and the joystick
     * then has nothing left to free on its own destruction. */
    SDLop_VirtualJoystickState *vs = j->virtual_state;
    j->virtual_state = NULL;
    j->virtual_device = false;

    SDLOP_JoystickRemoveDevice(j);

    if (vs) {
        if (vs->desc.Cleanup) {
            vs->desc.Cleanup(vs->desc.userdata);
        }
        SDLOP_free_virtual_state(vs);
    }
    return true;
}

bool SDL_IsJoystickVirtual(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return j && j->virtual_device;
}

/* Common gate for the virtual setters: the handle must be live and must be a
 * device the application is driving. A physical joystick answers "not virtual"
 * exactly as it did before this existed. */
static bool sdloP_virtual_gate(SDL_Joystick *joystick, const char *what)
{
    if (SDLOP_bad_joystick(joystick)) {
        return false;
    }
    if (!joystick->virtual_device || !joystick->virtual_state) {
        return SDL_SetError("Joystick is not virtual");
    }
    (void)what;
    return true;
}

bool SDL_SetJoystickVirtualAxis(SDL_Joystick *joystick, int axis, Sint16 value)
{
    if (!sdloP_virtual_gate(joystick, "axis")) {
        return false;
    }
    if (axis < 0 || axis >= joystick->num_axes) {
        return SDL_InvalidParamError("axis");
    }
    /* Reuse the ordinary send path, so a virtual axis produces the same
     * SDL_EVENT_JOYSTICK_AXIS_MOTION and SDL_EVENT_GAMEPAD_AXIS_MOTION events a
     * physical one does, including the "only on change" filtering. */
    SDLOP_JoystickSendAxis(joystick, (Uint8)axis, value);
    return true;
}

bool SDL_SetJoystickVirtualBall(SDL_Joystick *joystick, int ball, Sint16 xrel, Sint16 yrel)
{
    if (!sdloP_virtual_gate(joystick, "ball")) {
        return false;
    }
    if (ball < 0 || ball >= joystick->num_balls) {
        return SDL_InvalidParamError("ball");
    }
    /* Balls are relative motion: every call is an event, with no stored state
     * to compare against, which is how SDL treats them too. */
    if (SDLOP_joystick_events_enabled && (xrel || yrel)) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.jball.type = SDL_EVENT_JOYSTICK_BALL_MOTION;
        ev.jball.which = joystick->instance_id;
        ev.jball.ball = (Uint8)ball;
        ev.jball.xrel = xrel;
        ev.jball.yrel = yrel;
        SDLOP_push_input(&ev);
    }
    return true;
}

bool SDL_SetJoystickVirtualButton(SDL_Joystick *joystick, int button, bool down)
{
    if (!sdloP_virtual_gate(joystick, "button")) {
        return false;
    }
    if (button < 0 || button >= joystick->num_buttons) {
        return SDL_InvalidParamError("button");
    }
    SDLOP_JoystickSendButton(joystick, (Uint8)button, down);
    return true;
}

bool SDL_SetJoystickVirtualHat(SDL_Joystick *joystick, int hat, Uint8 value)
{
    if (!sdloP_virtual_gate(joystick, "hat")) {
        return false;
    }
    if (hat < 0 || hat >= joystick->num_hats) {
        return SDL_InvalidParamError("hat");
    }
    SDLOP_JoystickSendHat(joystick, (Uint8)hat, value);
    return true;
}

bool SDL_SetJoystickVirtualTouchpad(SDL_Joystick *joystick, int touchpad, int finger, bool down, float x, float y, float pressure)
{
    if (!sdloP_virtual_gate(joystick, "touchpad")) {
        return false;
    }
    if (touchpad < 0 || touchpad >= joystick->num_touchpads || !joystick->touchpads) {
        return SDL_InvalidParamError("touchpad");
    }
    if (finger < 0 || finger >= joystick->touchpads[touchpad].num_fingers) {
        return SDL_InvalidParamError("finger");
    }
    SDLOP_JoystickSendTouchpadFinger(joystick, touchpad, finger, down, x, y, pressure);
    return true;
}

/* A virtual joystick whose description declared sensors (SDL_VirtualJoystickDesc
 * nsensors/sensors) can now feed them. Before this, the call answered "Joystick
 * has no sensors" even for a device that had just announced some in
 * SDL_AttachVirtualJoystick, so `nsensors > 0` promised a stream nothing could
 * ever produce. Same contract as the other virtual setters: only a virtual
 * joystick qualifies, and the announced sensor has to be one it declared. */
bool SDL_SendJoystickVirtualSensorData(SDL_Joystick *joystick, SDL_SensorType type, Uint64 sensor_timestamp, const float *data, int num_values)
{
    if (!sdloP_virtual_gate(joystick, "sensor")) {
        return false;
    }
    if (!data || num_values <= 0) {
        return SDL_InvalidParamError("data");
    }
    if (!SDLOP_JoystickSensor(joystick, type)) {
        return SDL_SetError("This virtual joystick has no sensor of that type");
    }
    /* SDL3 delivers whatever the caller declares; the sensor model stores three
     * values, and a short or long vector is the caller's error, not silently
     * reshaped. */
    if (num_values != 3) {
        return SDL_SetError("Sensor data must have 3 values, got %d", num_values);
    }
    SDLOP_JoystickSendSensor(joystick, type, sensor_timestamp, data, num_values);
    return true;
}

SDL_PropertiesID SDL_GetJoystickProperties(SDL_Joystick *joystick)
{
    if (SDLOP_bad_joystick(joystick)) return 0;
    return SDL_SetError("Joystick properties are not supported"), 0;
}

const char *SDL_GetJoystickName(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->name : (SDLOP_bad_joystick(joystick), NULL);
}

const char *SDL_GetJoystickPath(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->path : (SDLOP_bad_joystick(joystick), NULL);
}

int SDL_GetJoystickPlayerIndex(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->player_index : (SDLOP_bad_joystick(joystick), -1);
}

bool SDL_SetJoystickPlayerIndex(SDL_Joystick *joystick, int player_index)
{
    if (SDLOP_bad_joystick(joystick)) return false;
    joystick->player_index = player_index;
    if (joystick->virtual_device && joystick->virtual_state &&
        joystick->virtual_state->desc.SetPlayerIndex) {
        joystick->virtual_state->desc.SetPlayerIndex(joystick->virtual_state->desc.userdata,
                                                     player_index);
    }
    return true;
}

SDL_GUID SDL_GetJoystickGUID(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->guid : (SDLOP_bad_joystick(joystick), SDLOP_zero_guid());
}

Uint16 SDL_GetJoystickVendor(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->vendor : (SDLOP_bad_joystick(joystick), 0);
}

Uint16 SDL_GetJoystickProduct(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->product : (SDLOP_bad_joystick(joystick), 0);
}

Uint16 SDL_GetJoystickProductVersion(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->version : (SDLOP_bad_joystick(joystick), 0);
}

Uint16 SDL_GetJoystickFirmwareVersion(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->firmware : (SDLOP_bad_joystick(joystick), 0);
}

const char *SDL_GetJoystickSerial(SDL_Joystick *joystick)
{
    if (SDLOP_bad_joystick(joystick)) return NULL;
    return NULL;
}

SDL_JoystickType SDL_GetJoystickType(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->type : (SDLOP_bad_joystick(joystick), SDL_JOYSTICK_TYPE_UNKNOWN);
}

void SDL_GetJoystickGUIDInfo(SDL_GUID guid, Uint16 *vendor, Uint16 *product, Uint16 *version, Uint16 *crc16)
{
    /* Port of SDL_joystick.c: standard form is bus, crc16, vendor, 0,
     * product, 0, version, driver (16-bit little-endian words). */
    const Uint8 *d = guid.data;
    Uint16 w[8];
    for (int i = 0; i < 8; i++) {
        w[i] = (Uint16)(d[i * 2] | (d[i * 2 + 1] << 8));
    }
    const Uint16 bus = w[0];
    const bool known_bus = (bus < ' ' || bus == 0xFF /* virtual */);
    const bool standard = known_bus && w[3] == 0 && w[5] == 0;
    if (vendor) {
        *vendor = standard ? w[2] : 0;
    }
    if (product) {
        *product = standard ? w[4] : 0;
    }
    if (version) {
        *version = standard ? w[6] : 0;
    }
    if (crc16) {
        *crc16 = known_bus ? w[1] : 0;
    }
}

bool SDL_JoystickConnected(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) && joystick->connected;
}

SDL_JoystickID SDL_GetJoystickID(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->instance_id : (SDLOP_bad_joystick(joystick), 0);
}

int SDL_GetNumJoystickAxes(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_axes : (SDLOP_bad_joystick(joystick), -1);
}

int SDL_GetNumJoystickBalls(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_balls : (SDLOP_bad_joystick(joystick), -1);
}

int SDL_GetNumJoystickHats(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_hats : (SDLOP_bad_joystick(joystick), -1);
}

int SDL_GetNumJoystickButtons(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_buttons : (SDLOP_bad_joystick(joystick), -1);
}

void SDL_SetJoystickEventsEnabled(bool enabled)
{
    SDLOP_joystick_events_enabled = enabled;
}

bool SDL_JoystickEventsEnabled(void)
{
    return SDLOP_joystick_events_enabled;
}

void SDL_UpdateJoysticks(void)
{
    SDLOP_JoystickPump();

    /* A virtual joystick has no fd to poll, so this is the only chance its
     * owner gets to push new state in. SDL calls the Update callback from
     * SDL_UpdateJoysticks() for the same reason.
     *
     * The callback may call SDL_DetachVirtualJoystick() on its own device --
     * a natural way to say "I am done" -- and detaching frees the joystick
     * when no handle to it is open. Walking the live list while calling out
     * would then dereference a freed node on the next step (which it did).
     * So collect the callbacks first, then invoke them with no pointer into
     * the list held. A device detached meanwhile is simply not reached, since
     * by then its entry has already been removed from the snapshot. */
    SDL_JoystickID pending[SDLOP_MAX_PENDING_UPDATES];
    int num_pending = 0;

    SDL_LockJoysticks();
    for (SDL_Joystick *j = SDLOP_joysticks; j && num_pending < SDLOP_MAX_PENDING_UPDATES; j = j->next) {
        if (j->connected && j->virtual_device && j->virtual_state &&
            j->virtual_state->desc.Update) {
            pending[num_pending++] = j->instance_id;
        }
    }
    SDL_UnlockJoysticks();

    /* Re-resolve each id at the moment of the call. Snapshotting the callback
     * and userdata instead is not enough: one device's Update may detach
     * another, and that device's Cleanup frees the application's userdata --
     * after which calling its stored Update would hand the application a
     * pointer it has already released. That is what an earlier version of this
     * did, and it is exactly the case this re-check exists to prevent. A device
     * detached by someone else in this same pass is simply skipped. */
    for (int i = 0; i < num_pending; ++i) {
        SDL_Joystick *j = SDLOP_JoystickFromInstanceID(pending[i]);
        if (j && j->connected && j->virtual_device && j->virtual_state &&
            j->virtual_state->desc.Update) {
            j->virtual_state->desc.Update(j->virtual_state->desc.userdata);
        }
    }
}

Sint16 SDL_GetJoystickAxis(SDL_Joystick *joystick, int axis)
{
    if (SDLOP_bad_joystick(joystick)) return 0;
    if (axis < 0 || axis >= joystick->num_axes) {
        SDL_InvalidParamError("axis");
        return 0;
    }
    return joystick->axes[axis];
}

bool SDL_GetJoystickAxisInitialState(SDL_Joystick *joystick, int axis, Sint16 *state)
{
    if (SDLOP_bad_joystick(joystick)) return false;
    if (axis < 0 || axis >= joystick->num_axes) {
        return SDL_InvalidParamError("axis");
    }
    if (state) *state = joystick->axes_initial[axis];
    return true;
}

bool SDL_GetJoystickBall(SDL_Joystick *joystick, int ball, int *dx, int *dy)
{
    (void)ball;
    if (SDLOP_bad_joystick(joystick)) return false;
    if (dx) *dx = 0;
    if (dy) *dy = 0;
    return SDL_SetError("Joystick has no trackballs");
}

Uint8 SDL_GetJoystickHat(SDL_Joystick *joystick, int hat)
{
    if (SDLOP_bad_joystick(joystick)) return SDL_HAT_CENTERED;
    if (hat < 0 || hat >= joystick->num_hats) {
        SDL_InvalidParamError("hat");
        return SDL_HAT_CENTERED;
    }
    return joystick->hats[hat];
}

bool SDL_GetJoystickButton(SDL_Joystick *joystick, int button)
{
    if (SDLOP_bad_joystick(joystick)) return false;
    if (button < 0 || button >= joystick->num_buttons) {
        SDL_InvalidParamError("button");
        return false;
    }
    return joystick->buttons[button];
}

bool SDL_RumbleJoystick(SDL_Joystick *joystick, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble, Uint32 duration_ms)
{
    if (SDLOP_bad_joystick(joystick)) {
        return false;
    }
    return SDLOP_JoystickRumble(joystick, low_frequency_rumble, high_frequency_rumble, duration_ms);
}

bool SDL_RumbleJoystickTriggers(SDL_Joystick *joystick, Uint16 left_rumble, Uint16 right_rumble, Uint32 duration_ms)
{
    if (SDLOP_bad_joystick(joystick)) {
        return false;
    }
    return SDLOP_JoystickRumbleTriggers(joystick, left_rumble, right_rumble, duration_ms);
}

bool SDL_SetJoystickLED(SDL_Joystick *joystick, Uint8 red, Uint8 green, Uint8 blue)
{
    if (SDLOP_bad_joystick(joystick)) {
        return false;
    }
    return SDLOP_JoystickSetLED(joystick, red, green, blue);
}

bool SDL_SendJoystickEffect(SDL_Joystick *joystick, const void *data, int size)
{
    if (SDLOP_bad_joystick(joystick)) {
        return false;
    }
    if (!data || size <= 0) {
        return SDL_InvalidParamError("data");
    }
    return SDLOP_JoystickSendEffect(joystick, data, size);
}

void SDL_CloseJoystick(SDL_Joystick *joystick)
{
    if (SDLOP_JoystickValid(joystick)) {
        SDLOP_release_joystick(joystick);
    }
}

SDL_JoystickConnectionState SDL_GetJoystickConnectionState(SDL_Joystick *joystick)
{
    if (!SDLOP_JoystickValid(joystick)) return SDL_JOYSTICK_CONNECTION_INVALID;
    return joystick->connected ? SDL_JOYSTICK_CONNECTION_WIRED : SDL_JOYSTICK_CONNECTION_UNKNOWN;
}

SDL_PowerState SDL_GetJoystickPowerInfo(SDL_Joystick *joystick, int *percent)
{
    if (percent) *percent = -1;
    if (!SDLOP_JoystickValid(joystick)) return SDL_POWERSTATE_ERROR;
    return SDL_POWERSTATE_UNKNOWN;
}
