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
static bool joystick_events_enabled = true;
static bool gamepad_events_enabled = true;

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

static bool no_gamepad(SDL_JoystickID instance_id)
{
    if (instance_id == 0) {
        return SDL_InvalidParamError("instance_id");
    }
    return SDL_SetError("Gamepad %" SDL_PRIu32 " not found", instance_id);
}

static SDL_GUID zero_guid(void)
{
    SDL_GUID guid;
    memset(&guid, 0, sizeof(guid));
    return guid;
}


/* ------------------------------------------------------------------ */
/* Real joystick / gamepad objects                                     */
/* ------------------------------------------------------------------ */

static SDL_Joystick *joysticks;
static SDL_Gamepad *gamepads;
static SDL_JoystickID next_instance_id = 1;
static int next_player_index;

static void sdloP_destroy_gamepad(SDL_Gamepad *gamepad)
{
    if (!gamepad) {
        return;
    }
    SDL_Gamepad **link = &gamepads;
    while (*link && *link != gamepad) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = gamepad->next;
    }
    gamepad->magic = 0;
    SDL_free(gamepad);
}

/* Defined with the virtual-joystick code below; the destroy path needs them
 * before that point. */
static void sdloP_free_virtual_state(SDLop_VirtualJoystickState *vs);

static void sdloP_destroy_joystick(SDL_Joystick *joystick)
{
    if (!joystick) {
        return;
    }
    SDL_Joystick **link = &joysticks;
    while (*link && *link != joystick) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = joystick->next;
    }
    joystick->magic = 0;
    SDL_free(joystick->name);
    SDL_free(joystick->path);
    SDL_free(joystick->axes);
    SDL_free(joystick->axes_initial);
    SDL_free(joystick->axis_codes);
    SDL_free(joystick->axis_min);
    SDL_free(joystick->axis_max);
    SDL_free(joystick->buttons);
    SDL_free(joystick->button_codes);
    SDL_free(joystick->hats);
    SDL_free(joystick->hats_info);
    SDL_free(joystick->sensors);
    if (joystick->touchpads) {
        for (int t = 0; t < joystick->num_touchpads; ++t) {
            SDL_free(joystick->touchpads[t].fingers);
        }
        SDL_free(joystick->touchpads);
    }
    if (joystick->virtual_state) {
        /* A virtual joystick destroyed while still attached (shutdown, or the
         * app dropped its handle) still owes the application one Cleanup. */
        if (joystick->virtual_state->desc.Cleanup) {
            joystick->virtual_state->desc.Cleanup(joystick->virtual_state->desc.userdata);
        }
        sdloP_free_virtual_state(joystick->virtual_state);
    }
    SDL_free(joystick);
}

static void sdloP_release_joystick(SDL_Joystick *joystick)
{
    if (!joystick) {
        return;
    }
    if (joystick->ref_count > 0) {
        --joystick->ref_count;
    }
    if (joystick->ref_count == 0 && joystick->gamepad_refs == 0 && !joystick->connected) {
        sdloP_destroy_joystick(joystick);
    }
}

bool SDLOP_JoystickValid(SDL_Joystick *joystick)
{
    return joystick && joystick->magic == SDLOP_JOYSTICK_MAGIC;
}

bool SDLOP_GamepadValid(SDL_Gamepad *gamepad)
{
    return gamepad && gamepad->magic == SDLOP_GAMEPAD_MAGIC && SDLOP_JoystickValid(gamepad->joystick);
}

SDL_Joystick *SDLOP_JoystickFromInstanceID(SDL_JoystickID instance_id)
{
    if (!instance_id) {
        return NULL;
    }
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
        if (j->instance_id == instance_id) {
            return j;
        }
    }
    return NULL;
}

static SDL_Gamepad *sdloP_gamepad_from_joystick(SDL_Joystick *joystick)
{
    for (SDL_Gamepad *g = gamepads; g; g = g->next) {
        if (g->joystick == joystick) {
            return g;
        }
    }
    return NULL;
}

SDL_GUID SDLOP_CreateJoystickGUID(Uint16 bus, Uint16 vendor, Uint16 product,
                                  Uint16 version, const char *name)
{
    /* Same layout as SDL3's SDL_CreateJoystickGUID() for standard devices. */
    SDL_GUID guid;
    SDL_zero(guid);
    Uint16 crc = 0;
    if (name && *name) {
        crc = SDL_crc16(crc, name, SDL_strlen(name));
    }
    Uint16 *w = (Uint16 *)guid.data;
    *w++ = SDL_Swap16LE(bus);
    *w++ = SDL_Swap16LE(crc);
    *w++ = SDL_Swap16LE(vendor);
    *w++ = 0;
    *w++ = SDL_Swap16LE(product);
    *w++ = 0;
    *w++ = SDL_Swap16LE(version);
    return guid;
}

static void sdloP_copy_arrays(SDL_Joystick *j, const SDLop_JoystickDeviceDesc *desc)
{
    if (desc->num_axes > 0 && desc->axes) {
        j->axis_codes = (Uint16 *)SDL_malloc((size_t)desc->num_axes * sizeof(Uint16));
        j->axis_min = (int *)SDL_malloc((size_t)desc->num_axes * sizeof(int));
        j->axis_max = (int *)SDL_malloc((size_t)desc->num_axes * sizeof(int));
        for (int i = 0; i < desc->num_axes; ++i) {
            j->axis_codes[i] = desc->axes[i].code;
            j->axis_min[i] = desc->axes[i].min;
            j->axis_max[i] = desc->axes[i].max;
        }
    }
    if (desc->num_buttons > 0 && desc->buttons) {
        j->button_codes = (Uint16 *)SDL_malloc((size_t)desc->num_buttons * sizeof(Uint16));
        for (int i = 0; i < desc->num_buttons; ++i) {
            j->button_codes[i] = desc->buttons[i];
        }
    }
    if (desc->num_hats > 0 && desc->hats) {
        j->hats_info = (SDLop_JoystickHatInfo *)SDL_malloc((size_t)desc->num_hats * sizeof(*j->hats_info));
        for (int i = 0; i < desc->num_hats; ++i) {
            j->hats_info[i] = desc->hats[i];
        }
    }
    /* A virtual joystick has no device node, so it has no evdev codes. Fill in
     * identity codes so everything downstream can index its arrays normally;
     * the gamepad mapping is set from button_mask/axis_mask afterwards. */
    if (desc->identity_codes) {
        if (desc->num_axes > 0 && !j->axis_codes) {
            j->axis_codes = (Uint16 *)SDL_malloc((size_t)desc->num_axes * sizeof(Uint16));
            j->axis_min = (int *)SDL_malloc((size_t)desc->num_axes * sizeof(int));
            j->axis_max = (int *)SDL_malloc((size_t)desc->num_axes * sizeof(int));
            if (j->axis_codes && j->axis_min && j->axis_max) {
                for (int i = 0; i < desc->num_axes; ++i) {
                    j->axis_codes[i] = (Uint16)i;
                    j->axis_min[i] = SDL_MIN_SINT16;
                    j->axis_max[i] = SDL_MAX_SINT16;
                }
            }
        }
        if (desc->num_buttons > 0 && !j->button_codes) {
            j->button_codes = (Uint16 *)SDL_malloc((size_t)desc->num_buttons * sizeof(Uint16));
            if (j->button_codes) {
                for (int i = 0; i < desc->num_buttons; ++i) {
                    j->button_codes[i] = (Uint16)i;
                }
            }
        }
    }
}

/* Invert an axis value for a control whose output range is 0..32767 (a
 * trigger). Arithmetic negation is the right inverse for an axis that spans
 * -32768..32767, but a trigger has no negative side, so "~" on a trigger must
 * complement the range instead: released (0) reads fully pressed and pressed
 * (32767) reads 0. Negating there produced -32767, a trigger value outside the
 * range a trigger can ever report. */
static Sint16 sdloP_invert_axis_value(int gpad_axis, Sint16 out)
{
    if (gpad_axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || gpad_axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
        return (Sint16)(SDL_MAX_SINT16 - out);
    }
    return (out == SDL_MIN_SINT16) ? SDL_MAX_SINT16 : (Sint16)-out;
}

/* Put a stored mapping onto a device's control tables. Controls the mapping
 * does not name keep whatever the built-in table gave them, so a partial
 * mapping (gamecontrollerdb lines usually name most, not all) cannot blank a
 * stick.
 *
 * Everything a binding can say is handled: axis->axis (with ~ and half-axis),
 * button->button, button->axis (a digital stand-in for a trigger or stick),
 * axis->button (press past the centre), and hat->button for a d-pad. Where a
 * control's source is not the plain 1:1 the tables assume, the transform is
 * recorded in gpad_*_src[] and the event path consults it -- otherwise the
 * binding would be stored, listed by SDL_GetGamepadMapping(), and inert. */
static void sdloP_apply_stored_mapping(SDL_Joystick *j)
{
    SDLop_GamepadMapping *m = SDLOP_GamepadMappingForGUID(j->guid);
    int kind, index, hat_mask, half;
    bool inverted;

    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
        j->gpad_axis_src[a].source = (Uint8)SDLOP_GP_SOURCE_AXIS;
        j->gpad_axis_src[a].invert = 0;
        j->gpad_axis_src[a].from = 0;
        j->gpad_axis_src[a].half = (Uint8)SDLOP_GP_HALF_NONE;
        j->gpad_axis_src[a].last_from_button = 0;
        half = (int)SDLOP_GP_HALF_NONE;
    }
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
        j->gpad_button_src[b].source = (Uint8)SDLOP_GP_SOURCE_BUTTON;
        j->gpad_button_src[b].from = 0;
        j->gpad_button_src[b].mask = 0;
        j->gpad_button_edge[b] = false;
    }
    if (!m) {
        return;
    }

    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
        if (!SDLOP_GamepadMappingLookup(m, true, a, &kind, &index, NULL, &inverted, &half)) {
            continue;
        }
        if (kind == SDLOP_GP_SOURCE_AXIS) {
            if (index < 0 || index > 0xff) {
                continue;
            }
            j->gpad_axis[a] = (Uint8)index;
            j->gpad_axis_src[a].source = (Uint8)SDLOP_GP_SOURCE_AXIS;
            j->gpad_axis_src[a].invert = inverted ? 1 : 0;
            j->gpad_axis_src[a].half = (Uint8)half;
        } else if (kind == SDLOP_GP_SOURCE_BUTTON) {
            if (index < 0 || index >= j->num_buttons) {
                continue;
            }
            /* A button driving an axis: full deflection while held. The axis
             * table holds axis indices, so this cannot be expressed there; the
             * source record is what the event path reads. */
            j->gpad_axis[a] = 0xff;
            j->gpad_axis_src[a].source = (Uint8)SDLOP_GP_SOURCE_BUTTON;
            j->gpad_axis_src[a].invert = inverted ? 1 : 0;
            j->gpad_axis_src[a].half = (Uint8)half;
            j->gpad_axis_src[a].from = (Uint8)index;
        }
    }
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
        if (!SDLOP_GamepadMappingLookup(m, false, b, &kind, &index, &hat_mask, &inverted, NULL)) {
            continue;
        }
        if (kind == SDLOP_GP_SOURCE_BUTTON) {
            if (index < 0 || index >= j->num_buttons) {
                continue;
            }
            j->gpad_button[b] = (Uint8)index;
            j->gpad_button_src[b].source = (Uint8)SDLOP_GP_SOURCE_BUTTON;
        } else if (kind == SDLOP_GP_SOURCE_AXIS) {
            /* An axis driving a button, e.g. a trigger bit on an axis. The
             * button table holds button indices, so record the axis instead and
             * let the event path derive the press. */
            if (index < 0 || index >= j->num_axes) {
                continue;
            }
            j->gpad_button[b] = 0xff;
            j->gpad_button_src[b].source = (Uint8)SDLOP_GP_SOURCE_AXIS;
            j->gpad_button_src[b].from = (Uint8)index;
        } else if (kind == SDLOP_GP_SOURCE_HAT) {
            if (index < 0 || index >= j->num_hats) {
                continue;
            }
            /* dpad directions already come from hat 0 by default; this makes an
             * explicit binding to another hat (or another direction) work by
             * recording which direction of which hat feeds this button. */
            j->gpad_button[b] = 0xff;
            j->gpad_button_src[b].source = (Uint8)SDLOP_GP_SOURCE_HAT;
            j->gpad_button_src[b].from = (Uint8)index;
            j->gpad_button_src[b].mask = (Uint8)(hat_mask & 0x0f);
        }
    }

    /* Prime the edge caches with what each transformed control reports *now*.
     * Both emitters are edge-triggered and only run when some input changes, so
     * a cache left at 0 says "nothing has been delivered", not "what the
     * control currently reads". Two ways that went wrong:
     *
     *   - a control whose idle value is not 0 -- an inverted trigger
     *     ("lefttrigger:b2~" rests at 32767) -- was never announced, because
     *     the first real press moved it to 0 and the edge check could not tell
     *     that from the 0 it started with;
     *   - re-applying a mapping (the only writer besides the emitters) reset
     *     the caches to a value the hardware did not necessarily have, which is
     *     the "cache with two writers" problem: whoever edits the tables has to
     *     keep them true.
     *
     * Priming from the live state makes both fall out: the cache describes the
     * device, not the mapping's history.
     *
     * Only the button-driven axes need this. gpad_button_edge[] starts false
     * and an axis-driven button is recomputed from the axis on the first
     * emitter run, so an unprimed entry there cannot invent a press -- priming
     * it too was removed as unobservable dead weight. */
    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
        int button = j->gpad_axis_src[a].from;
        Sint16 idle;
        if (j->gpad_axis_src[a].source != (Uint8)SDLOP_GP_SOURCE_BUTTON ||
            button < 0 || button >= j->num_buttons) {
            continue;
        }
        idle = j->buttons && j->buttons[button] ? SDL_MAX_SINT16 : 0;
        if (j->gpad_axis_src[a].invert) {
            idle = sdloP_invert_axis_value(a, idle);
        }
        j->gpad_axis_src[a].last_from_button = idle;
    }
}

static void sdloP_setup_gamepad(SDL_Joystick *j)
{
    memset(j->gpad_axis, 0xff, sizeof(j->gpad_axis));
    memset(j->gpad_button, 0xff, sizeof(j->gpad_button));
    j->gpad_hat = -1;
    if (!j->is_gamepad) {
        return;
    }
#ifdef __linux__
    static const struct { Uint16 code; SDL_GamepadAxis axis; } axis_map[] = {
        { ABS_X, SDL_GAMEPAD_AXIS_LEFTX }, { ABS_Y, SDL_GAMEPAD_AXIS_LEFTY },
        { ABS_RX, SDL_GAMEPAD_AXIS_RIGHTX }, { ABS_RY, SDL_GAMEPAD_AXIS_RIGHTY },
        { ABS_Z, SDL_GAMEPAD_AXIS_LEFT_TRIGGER }, { ABS_RZ, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER },
    };
    static const struct { Uint16 code; SDL_GamepadButton button; } button_map[] = {
        { BTN_SOUTH, SDL_GAMEPAD_BUTTON_SOUTH }, { BTN_EAST, SDL_GAMEPAD_BUTTON_EAST },
        { BTN_WEST, SDL_GAMEPAD_BUTTON_WEST }, { BTN_NORTH, SDL_GAMEPAD_BUTTON_NORTH },
        { BTN_TL, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER }, { BTN_TR, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER },
        { BTN_SELECT, SDL_GAMEPAD_BUTTON_BACK }, { BTN_START, SDL_GAMEPAD_BUTTON_START },
        { BTN_MODE, SDL_GAMEPAD_BUTTON_GUIDE }, { BTN_THUMBL, SDL_GAMEPAD_BUTTON_LEFT_STICK },
        { BTN_THUMBR, SDL_GAMEPAD_BUTTON_RIGHT_STICK },
    };
    for (int i = 0; i < j->num_axes; ++i) {
        for (size_t k = 0; k < SDL_arraysize(axis_map); ++k) {
            if (j->axis_codes[i] == axis_map[k].code) {
                j->gpad_axis[axis_map[k].axis] = (Uint8)i;
            }
        }
    }
    for (int i = 0; i < j->num_buttons; ++i) {
        for (size_t k = 0; k < SDL_arraysize(button_map); ++k) {
            if (j->button_codes[i] == button_map[k].code) {
                j->gpad_button[button_map[k].button] = (Uint8)i;
            }
        }
    }
    if (j->num_hats > 0) {
        j->gpad_hat = 0;
    }
#endif
    /* A mapping the app stored for this GUID wins over the built-in table
     * above; that table is only the fallback for pads nothing describes. This
     * is the step that makes SDL_AddGamepadMappingsFromFile and
     * SDL_SetGamepadMapping affect what a device reports, not just what
     * SDL_GetGamepadMappings answers. */
    sdloP_apply_stored_mapping(j);
}

/* Installed by the evdev backend (src/SDL_joystick_evdev.c). Kept as hooks
 * rather than a direct call so the joystick core still builds and links when
 * there is no evdev backend at all (the dummy build, Windows, the web build). */
bool (*sdlop_joystick_rumble_impl)(SDL_Joystick *joystick, Uint16 low_frequency,
                                   Uint16 high_frequency, Uint32 duration_ms);
bool (*sdlop_joystick_rumble_triggers_impl)(SDL_Joystick *joystick, Uint16 left,
                                            Uint16 right, Uint32 duration_ms);

SDL_Joystick *SDLOP_JoystickAddDevice(const SDLop_JoystickDeviceDesc *desc, void *driverdata)
{
    if (!desc || !desc->name) {
        return NULL;
    }
    SDL_Joystick *j = (SDL_Joystick *)SDL_calloc(1, sizeof(*j));
    if (!j) {
        return NULL;
    }
    j->magic = SDLOP_JOYSTICK_MAGIC;
    j->instance_id = next_instance_id++;
    j->name = SDL_strdup(desc->name);
    j->path = desc->path ? SDL_strdup(desc->path) : NULL;
    j->bus = desc->bus;
    j->vendor = desc->vendor;
    j->product = desc->product;
    j->version = desc->version;
    j->firmware = desc->firmware;
    j->type = desc->type;
    j->is_gamepad = desc->is_gamepad;
    j->gamepad_type = desc->is_gamepad ? desc->gamepad_type : SDL_GAMEPAD_TYPE_UNKNOWN;
    j->player_index = desc->is_gamepad ? next_player_index++ : -1;
    j->connected = true;
    j->num_axes = desc->num_axes;
    j->num_buttons = desc->num_buttons;
    j->num_hats = desc->num_hats;
    j->axes = (Sint16 *)SDL_calloc((size_t)(j->num_axes ? j->num_axes : 1), sizeof(Sint16));
    j->axes_initial = (Sint16 *)SDL_calloc((size_t)(j->num_axes ? j->num_axes : 1), sizeof(Sint16));
    j->buttons = (bool *)SDL_calloc((size_t)(j->num_buttons ? j->num_buttons : 1), sizeof(bool));
    j->hats = (Uint8 *)SDL_calloc((size_t)(j->num_hats ? j->num_hats : 1), sizeof(Uint8));
    if (desc->axes_initial) {
        SDL_memcpy(j->axes, desc->axes_initial, (size_t)j->num_axes * sizeof(Sint16));
        SDL_memcpy(j->axes_initial, desc->axes_initial, (size_t)j->num_axes * sizeof(Sint16));
    }
    if (desc->buttons_initial) {
        SDL_memcpy(j->buttons, desc->buttons_initial, (size_t)j->num_buttons * sizeof(bool));
    }
    if (desc->hats_initial) {
        SDL_memcpy(j->hats, desc->hats_initial, (size_t)j->num_hats * sizeof(Uint8));
    }
    sdloP_copy_arrays(j, desc);
    /* Announce the device's sensors before the ADDED event goes out, so a
     * handler that reacts to the add can already query and enable them. */
    for (int i = 0; i < desc->num_sensors && i < (int)SDL_arraysize(desc->sensor_types); ++i) {
        SDLop_JoystickSensorInfo *announced =
            SDLOP_JoystickAddSensor(j, desc->sensor_types[i], desc->sensor_rate);
        /* Copy through the pointer that was returned, not through index i: the
         * sensor that ends up holding this type need not be the i-th one. */
        if (announced) {
            SDL_memcpy(announced->codes, desc->sensor_codes[i], sizeof(announced->codes));
        }
    }
    SDLOP_JoystickSetRumbleSupport(j, desc->has_rumble, desc->has_trigger_rumble);
    j->guid = SDLOP_CreateJoystickGUID(desc->bus, desc->vendor, desc->product, desc->version, desc->name);
    sdloP_setup_gamepad(j);
    j->driverdata = driverdata;

    SDL_LockJoysticks();
    j->next = joysticks;
    joysticks = j;
    SDL_UnlockJoysticks();
    SDLOP_JoystickSendDeviceEvent(j, SDL_EVENT_JOYSTICK_ADDED);
    if (j->is_gamepad) {
        SDLOP_JoystickSendDeviceEvent(j, SDL_EVENT_GAMEPAD_ADDED);
    }
    return j;
}

void SDLOP_JoystickRemoveDevice(SDL_Joystick *joystick)
{
    if (!SDLOP_JoystickValid(joystick)) {
        return;
    }
    SDL_LockJoysticks();
    joystick->connected = false;
    SDL_Joystick **link = &joysticks;
    while (*link && *link != joystick) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = joystick->next;
        joystick->next = NULL;
    }
    SDL_UnlockJoysticks();
    SDLOP_JoystickSendDeviceEvent(joystick, SDL_EVENT_JOYSTICK_REMOVED);
    if (joystick->is_gamepad) {
        SDLOP_JoystickSendDeviceEvent(joystick, SDL_EVENT_GAMEPAD_REMOVED);
    }
    if (joystick->ref_count == 0 && joystick->gamepad_refs == 0) {
        sdloP_destroy_joystick(joystick);
    }
}

void SDLOP_JoystickQuitAllDevices(void)
{
    SDL_LockJoysticks();
    while (gamepads) {
        sdloP_destroy_gamepad(gamepads);
    }
    while (joysticks) {
        SDL_Joystick *j = joysticks;
        joysticks = j->next;
        j->connected = false;
        sdloP_destroy_joystick(j);
    }
    next_instance_id = 1;
    next_player_index = 0;
    SDL_UnlockJoysticks();
}

static void sdloP_push_input(SDL_Event *event)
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
static bool sdloP_gamepad_axis_from_joystick(SDL_Joystick *j, int g, Sint16 *out, bool clamp_half)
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

static bool sdloP_bad_joystick(SDL_Joystick *joystick)
{
    if (!SDLOP_JoystickValid(joystick)) {
        SDL_InvalidParamError("joystick");
        return true;
    }
    return false;
}

static bool sdloP_bad_gamepad(SDL_Gamepad *gamepad)
{
    if (!SDLOP_GamepadValid(gamepad)) {
        SDL_InvalidParamError("gamepad");
        return true;
    }
    return false;
}

static SDL_Joystick *sdloP_gamepad_joystick(SDL_JoystickID instance_id);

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
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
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
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
        if (j->connected) ++n;
    }
    SDL_JoystickID *ids = (SDL_JoystickID *)SDL_calloc((size_t)n + 1, sizeof(SDL_JoystickID));
    if (!ids) {
        SDL_OutOfMemory();
        if (count) *count = 0;
    } else {
        int i = 0;
        for (SDL_Joystick *j = joysticks; j; j = j->next) {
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
    return j ? j->guid : zero_guid();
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
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
        if (j->connected && j->player_index == player_index) return j;
    }
    return NULL;
}

/* How many virtual devices SDL_UpdateJoysticks() will service per call. A
 * fixed bound keeps that function allocation-free; virtual devices are
 * application-created, so a handful is the realistic case. */
#define SDLOP_MAX_PENDING_UPDATES 32


static void sdloP_free_virtual_state(SDLop_VirtualJoystickState *vs)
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
            sdloP_free_virtual_state(vs);
            return SDL_SetError("Virtual joystick has %u touchpads but no descriptions",
                                (unsigned)desc->ntouchpads), 0;
        }
        vs->touchpads = (SDL_VirtualJoystickTouchpadDesc *)SDL_calloc(
            desc->ntouchpads, sizeof(*vs->touchpads));
        vs->pad_state = (SDLop_JoystickTouchpad *)SDL_calloc(
            desc->ntouchpads, sizeof(*vs->pad_state));
        if (!vs->touchpads || !vs->pad_state) {
            sdloP_free_virtual_state(vs);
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
                    sdloP_free_virtual_state(vs);
                    return SDL_OutOfMemory(), 0;
                }
            }
        }
    }

    if (desc->nsensors > 0) {
        if (!desc->sensors) {
            sdloP_free_virtual_state(vs);
            return SDL_SetError("Virtual joystick has %u sensors but no descriptions",
                                (unsigned)desc->nsensors), 0;
        }
        vs->sensor_descs = (SDL_VirtualJoystickSensorDesc *)SDL_calloc(
            desc->nsensors, sizeof(*vs->sensor_descs));
        if (!vs->sensor_descs) {
            sdloP_free_virtual_state(vs);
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
        sdloP_free_virtual_state(vs);
        return 0;
    }
    joystick->virtual_state = vs;
    joystick->virtual_device = true;

    /* The masks are defaults, not the last word. A virtual device's axes and
     * buttons are numbered by the caller -- axis n is SDL_GAMEPAD_AXIS n -- so
     * the mask says which of them are real, which is the answer for a device
     * with no device node and therefore no evdev codes to map from.
     *
     * The add above already ran sdloP_apply_stored_mapping(), because an app is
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
        sdloP_free_virtual_state(vs);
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
    if (sdloP_bad_joystick(joystick)) {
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
    if (joystick_events_enabled && (xrel || yrel)) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.jball.type = SDL_EVENT_JOYSTICK_BALL_MOTION;
        ev.jball.which = joystick->instance_id;
        ev.jball.ball = (Uint8)ball;
        ev.jball.xrel = xrel;
        ev.jball.yrel = yrel;
        sdloP_push_input(&ev);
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
    if (sdloP_bad_joystick(joystick)) return 0;
    return SDL_SetError("Joystick properties are not supported"), 0;
}

const char *SDL_GetJoystickName(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->name : (sdloP_bad_joystick(joystick), NULL);
}

const char *SDL_GetJoystickPath(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->path : (sdloP_bad_joystick(joystick), NULL);
}

int SDL_GetJoystickPlayerIndex(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->player_index : (sdloP_bad_joystick(joystick), -1);
}

bool SDL_SetJoystickPlayerIndex(SDL_Joystick *joystick, int player_index)
{
    if (sdloP_bad_joystick(joystick)) return false;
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
    return SDLOP_JoystickValid(joystick) ? joystick->guid : (sdloP_bad_joystick(joystick), zero_guid());
}

Uint16 SDL_GetJoystickVendor(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->vendor : (sdloP_bad_joystick(joystick), 0);
}

Uint16 SDL_GetJoystickProduct(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->product : (sdloP_bad_joystick(joystick), 0);
}

Uint16 SDL_GetJoystickProductVersion(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->version : (sdloP_bad_joystick(joystick), 0);
}

Uint16 SDL_GetJoystickFirmwareVersion(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->firmware : (sdloP_bad_joystick(joystick), 0);
}

const char *SDL_GetJoystickSerial(SDL_Joystick *joystick)
{
    if (sdloP_bad_joystick(joystick)) return NULL;
    return NULL;
}

SDL_JoystickType SDL_GetJoystickType(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->type : (sdloP_bad_joystick(joystick), SDL_JOYSTICK_TYPE_UNKNOWN);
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
    return SDLOP_JoystickValid(joystick) ? joystick->instance_id : (sdloP_bad_joystick(joystick), 0);
}

int SDL_GetNumJoystickAxes(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_axes : (sdloP_bad_joystick(joystick), -1);
}

int SDL_GetNumJoystickBalls(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_balls : (sdloP_bad_joystick(joystick), -1);
}

int SDL_GetNumJoystickHats(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_hats : (sdloP_bad_joystick(joystick), -1);
}

int SDL_GetNumJoystickButtons(SDL_Joystick *joystick)
{
    return SDLOP_JoystickValid(joystick) ? joystick->num_buttons : (sdloP_bad_joystick(joystick), -1);
}

void SDL_SetJoystickEventsEnabled(bool enabled)
{
    joystick_events_enabled = enabled;
}

bool SDL_JoystickEventsEnabled(void)
{
    return joystick_events_enabled;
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
    for (SDL_Joystick *j = joysticks; j && num_pending < SDLOP_MAX_PENDING_UPDATES; j = j->next) {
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
    if (sdloP_bad_joystick(joystick)) return 0;
    if (axis < 0 || axis >= joystick->num_axes) {
        SDL_InvalidParamError("axis");
        return 0;
    }
    return joystick->axes[axis];
}

bool SDL_GetJoystickAxisInitialState(SDL_Joystick *joystick, int axis, Sint16 *state)
{
    if (sdloP_bad_joystick(joystick)) return false;
    if (axis < 0 || axis >= joystick->num_axes) {
        return SDL_InvalidParamError("axis");
    }
    if (state) *state = joystick->axes_initial[axis];
    return true;
}

bool SDL_GetJoystickBall(SDL_Joystick *joystick, int ball, int *dx, int *dy)
{
    (void)ball;
    if (sdloP_bad_joystick(joystick)) return false;
    if (dx) *dx = 0;
    if (dy) *dy = 0;
    return SDL_SetError("Joystick has no trackballs");
}

Uint8 SDL_GetJoystickHat(SDL_Joystick *joystick, int hat)
{
    if (sdloP_bad_joystick(joystick)) return SDL_HAT_CENTERED;
    if (hat < 0 || hat >= joystick->num_hats) {
        SDL_InvalidParamError("hat");
        return SDL_HAT_CENTERED;
    }
    return joystick->hats[hat];
}

bool SDL_GetJoystickButton(SDL_Joystick *joystick, int button)
{
    if (sdloP_bad_joystick(joystick)) return false;
    if (button < 0 || button >= joystick->num_buttons) {
        SDL_InvalidParamError("button");
        return false;
    }
    return joystick->buttons[button];
}

bool SDL_RumbleJoystick(SDL_Joystick *joystick, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble, Uint32 duration_ms)
{
    if (sdloP_bad_joystick(joystick)) {
        return false;
    }
    return SDLOP_JoystickRumble(joystick, low_frequency_rumble, high_frequency_rumble, duration_ms);
}

bool SDL_RumbleJoystickTriggers(SDL_Joystick *joystick, Uint16 left_rumble, Uint16 right_rumble, Uint32 duration_ms)
{
    if (sdloP_bad_joystick(joystick)) {
        return false;
    }
    return SDLOP_JoystickRumbleTriggers(joystick, left_rumble, right_rumble, duration_ms);
}

bool SDL_SetJoystickLED(SDL_Joystick *joystick, Uint8 red, Uint8 green, Uint8 blue)
{
    if (sdloP_bad_joystick(joystick)) {
        return false;
    }
    return SDLOP_JoystickSetLED(joystick, red, green, blue);
}

bool SDL_SendJoystickEffect(SDL_Joystick *joystick, const void *data, int size)
{
    if (sdloP_bad_joystick(joystick)) {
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
        sdloP_release_joystick(joystick);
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

/* ------------------------------------------------------------------ */
/* Gamepad: string / enum helpers (pure, same as stock)                */
/* ------------------------------------------------------------------ */

static const char *map_StringForGamepadType[] = {
    "unknown", "standard", "xbox360", "xboxone", "ps3", "ps4", "ps5",
    "switchpro", "joyconleft", "joyconright", "joyconpair", "gamecube", "steam"
};
SDL_COMPILE_TIME_ASSERT(map_StringForGamepadType, SDL_arraysize(map_StringForGamepadType) == SDL_GAMEPAD_TYPE_COUNT);

static const char *map_StringForGamepadAxis[] = {
    "leftx", "lefty", "rightx", "righty", "lefttrigger", "righttrigger"
};
SDL_COMPILE_TIME_ASSERT(map_StringForGamepadAxis, SDL_arraysize(map_StringForGamepadAxis) == SDL_GAMEPAD_AXIS_COUNT);

static const char *map_StringForGamepadButton[] = {
    "a", "b", "x", "y", "back", "guide", "start", "leftstick", "rightstick",
    "leftshoulder", "rightshoulder", "dpup", "dpdown", "dpleft", "dpright",
    "misc1", "paddle1", "paddle2", "paddle3", "paddle4", "touchpad",
    "misc2", "misc3", "misc4", "misc5", "misc6"
};
SDL_COMPILE_TIME_ASSERT(map_StringForGamepadButton, SDL_arraysize(map_StringForGamepadButton) == SDL_GAMEPAD_BUTTON_COUNT);

SDL_GamepadType SDL_GetGamepadTypeFromString(const char *str)
{
    if (!str || !*str) {
        return SDL_GAMEPAD_TYPE_UNKNOWN;
    }
    if (*str == '+' || *str == '-') {
        ++str;
    }
    for (int i = 0; i < (int)SDL_arraysize(map_StringForGamepadType); ++i) {
        if (strcasecmp(str, map_StringForGamepadType[i]) == 0) {
            return (SDL_GamepadType)i;
        }
    }
    return SDL_GAMEPAD_TYPE_UNKNOWN;
}

const char *SDL_GetGamepadStringForType(SDL_GamepadType type)
{
    if (type >= SDL_GAMEPAD_TYPE_STANDARD && type < SDL_GAMEPAD_TYPE_COUNT) {
        return map_StringForGamepadType[type];
    }
    return NULL;
}

SDL_GamepadAxis SDL_GetGamepadAxisFromString(const char *str)
{
    if (!str || !*str) {
        return SDL_GAMEPAD_AXIS_INVALID;
    }
    if (*str == '+' || *str == '-') {
        ++str;
    }
    for (int i = 0; i < (int)SDL_arraysize(map_StringForGamepadAxis); ++i) {
        if (strcasecmp(str, map_StringForGamepadAxis[i]) == 0) {
            return (SDL_GamepadAxis)i;
        }
    }
    return SDL_GAMEPAD_AXIS_INVALID;
}

const char *SDL_GetGamepadStringForAxis(SDL_GamepadAxis axis)
{
    if (axis > SDL_GAMEPAD_AXIS_INVALID && axis < SDL_GAMEPAD_AXIS_COUNT) {
        return map_StringForGamepadAxis[axis];
    }
    return NULL;
}

SDL_GamepadButton SDL_GetGamepadButtonFromString(const char *str)
{
    if (!str || !*str) {
        return SDL_GAMEPAD_BUTTON_INVALID;
    }
    for (int i = 0; i < (int)SDL_arraysize(map_StringForGamepadButton); ++i) {
        if (strcasecmp(str, map_StringForGamepadButton[i]) == 0) {
            return (SDL_GamepadButton)i;
        }
    }
    return SDL_GAMEPAD_BUTTON_INVALID;
}

const char *SDL_GetGamepadStringForButton(SDL_GamepadButton button)
{
    if (button > SDL_GAMEPAD_BUTTON_INVALID && button < SDL_GAMEPAD_BUTTON_COUNT) {
        return map_StringForGamepadButton[button];
    }
    return NULL;
}

SDL_GamepadButtonLabel SDL_GetGamepadButtonLabelForType(SDL_GamepadType type, SDL_GamepadButton button)
{
    /* face style per type, then label per face button (SDL_gamepad.c) */
    static const SDL_GamepadButtonLabel abxy[4] = {
        SDL_GAMEPAD_BUTTON_LABEL_A, SDL_GAMEPAD_BUTTON_LABEL_B,
        SDL_GAMEPAD_BUTTON_LABEL_X, SDL_GAMEPAD_BUTTON_LABEL_Y
    };
    static const SDL_GamepadButtonLabel axby[4] = {
        SDL_GAMEPAD_BUTTON_LABEL_A, SDL_GAMEPAD_BUTTON_LABEL_X,
        SDL_GAMEPAD_BUTTON_LABEL_B, SDL_GAMEPAD_BUTTON_LABEL_Y
    };
    static const SDL_GamepadButtonLabel bayx[4] = {
        SDL_GAMEPAD_BUTTON_LABEL_B, SDL_GAMEPAD_BUTTON_LABEL_A,
        SDL_GAMEPAD_BUTTON_LABEL_Y, SDL_GAMEPAD_BUTTON_LABEL_X
    };
    static const SDL_GamepadButtonLabel sony[4] = {
        SDL_GAMEPAD_BUTTON_LABEL_CROSS, SDL_GAMEPAD_BUTTON_LABEL_CIRCLE,
        SDL_GAMEPAD_BUTTON_LABEL_SQUARE, SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE
    };
    /* SOUTH, EAST, WEST, NORTH are 0..3 */
    if (button < SDL_GAMEPAD_BUTTON_SOUTH || button > SDL_GAMEPAD_BUTTON_NORTH) {
        return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
    }
    switch (type) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5:
        return sony[button];
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        return bayx[button];
    case SDL_GAMEPAD_TYPE_GAMECUBE:
        return axby[button];
    default:
        return abxy[button];
    }
}

/* ------------------------------------------------------------------ */
/* Gamepad: mappings                                                   */
/* ------------------------------------------------------------------ */

/* SDL_GetGamepadMapping() answers with the mapping actually in force: the
 * stored one when the app (or a loaded file) supplied one for this GUID, and
 * the synthesised one otherwise. */
char *SDL_GetGamepadMapping(SDL_Gamepad *gamepad)
{
    SDLop_GamepadMapping *stored;

    if (!SDLOP_GamepadValid(gamepad)) {
        return (sdloP_bad_gamepad(gamepad), NULL);
    }
    stored = SDLOP_GamepadMappingForGUID(gamepad->joystick->guid);
    if (stored) {
        const char *text = SDLOP_GamepadMappingText(stored);
        if (text) {
            return SDL_strdup(text);
        }
    }
    return SDLOP_GamepadMappingString(gamepad->joystick);
}

/* Re-apply the stored mappings to every connected gamepad. Called when the
 * table changes: without it a mapping added after the device was discovered
 * would sit in the table until the device was unplugged, which is the
 * "stored but never consulted" complaint in the review. */
void SDLOP_RefreshGamepadMappings(void)
{
    /* An app may add mappings before SDL_Init, so there may be no subsystem to
     * lock and no devices to walk. */
    if (!SDL_WasInit(SDL_INIT_JOYSTICK) && !SDL_WasInit(SDL_INIT_GAMEPAD)) {
        return;
    }
    SDL_LockJoysticks();
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
        /* Virtual joysticks are excluded on purpose: their control tables come
         * from axis_mask/button_mask at attach time and nothing re-derives
         * them, so re-running setup (which starts by clearing both tables to
         * 0xff) would drop the mask and make e.g. SOUTH stop reporting as
         * present -- triggered by a mapping for a completely unrelated GUID,
         * which is what loading gamecontrollerdb.txt at startup does. */
        if (j->is_gamepad && !j->virtual_device) {
            sdloP_setup_gamepad(j);
        }
    }
    SDL_UnlockJoysticks();
}

/* The stored mapping table lives in src/SDL_gamepad_mapping.c and asks for a
 * connected device through this, because `joysticks` is private here. */
SDL_Joystick *SDLOP_JoystickForGUID(SDL_GUID guid)
{
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
        if (SDL_memcmp(&j->guid, &guid, sizeof(guid)) == 0) {
            return j;
        }
    }
    return NULL;
}

/* The stored mapping table lives in src/SDL_gamepad_mapping.c. */


/* ------------------------------------------------------------------ */
/* Gamepad helpers                                                     */
/* ------------------------------------------------------------------ */

static SDL_Joystick *sdloP_gamepad_joystick(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = SDLOP_JoystickFromInstanceID(instance_id);
    return (j && j->is_gamepad) ? j : NULL;
}

static SDL_Gamepad *sdloP_open_gamepad(SDL_Joystick *joystick)
{
    SDL_Gamepad *g = sdloP_gamepad_from_joystick(joystick);
    if (!g) {
        g = (SDL_Gamepad *)SDL_calloc(1, sizeof(*g));
        if (!g) {
            SDL_OutOfMemory();
            return NULL;
        }
        g->magic = SDLOP_GAMEPAD_MAGIC;
        g->joystick = joystick;
        g->next = gamepads;
        gamepads = g;
        ++joystick->gamepad_refs;
        ++joystick->ref_count; /* opening a gamepad opens its joystick */
    }
    ++g->ref_count;
    return g;
}

/* ------------------------------------------------------------------ */
/* Gamepad: enumeration and devices                                    */
/* ------------------------------------------------------------------ */

bool SDL_HasGamepad(void)
{
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
        if (j->connected && j->is_gamepad) return true;
    }
    return false;
}

SDL_JoystickID *SDL_GetGamepads(int *count)
{
    int n = 0;
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
        if (j->connected && j->is_gamepad) ++n;
    }
    SDL_JoystickID *ids = (SDL_JoystickID *)SDL_calloc((size_t)n + 1, sizeof(SDL_JoystickID));
    if (!ids) {
        SDL_OutOfMemory();
        if (count) *count = 0;
        return NULL;
    }
    int i = 0;
    for (SDL_Joystick *j = joysticks; j; j = j->next) {
        if (j->connected && j->is_gamepad) ids[i++] = j->instance_id;
    }
    if (count) *count = n;
    return ids;
}

bool SDL_IsGamepad(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j && j->connected;
}

const char *SDL_GetGamepadNameForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? j->name : NULL;
}

const char *SDL_GetGamepadPathForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? j->path : NULL;
}

int SDL_GetGamepadPlayerIndexForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? j->player_index : -1;
}

SDL_GUID SDL_GetGamepadGUIDForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? j->guid : zero_guid();
}

Uint16 SDL_GetGamepadVendorForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? j->vendor : 0;
}

Uint16 SDL_GetGamepadProductForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? j->product : 0;
}

Uint16 SDL_GetGamepadProductVersionForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? j->version : 0;
}

SDL_GamepadType SDL_GetGamepadTypeForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? j->gamepad_type : SDL_GAMEPAD_TYPE_UNKNOWN;
}

SDL_GamepadType SDL_GetRealGamepadTypeForID(SDL_JoystickID instance_id)
{
    return SDL_GetGamepadTypeForID(instance_id);
}

char *SDL_GetGamepadMappingForID(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    return j ? SDLOP_GamepadMappingString(j) : NULL;
}

SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID instance_id)
{
    SDL_Joystick *j = sdloP_gamepad_joystick(instance_id);
    if (!j || !j->connected) {
        no_gamepad(instance_id);
        return NULL;
    }
    return sdloP_open_gamepad(j);
}

SDL_Gamepad *SDL_GetGamepadFromID(SDL_JoystickID instance_id)
{
    for (SDL_Gamepad *g = gamepads; g; g = g->next) {
        if (SDLOP_GamepadValid(g) && g->joystick->instance_id == instance_id) return g;
    }
    return NULL;
}

SDL_Gamepad *SDL_GetGamepadFromPlayerIndex(int player_index)
{
    if (player_index < 0) return NULL;
    for (SDL_Gamepad *g = gamepads; g; g = g->next) {
        if (SDLOP_GamepadValid(g) && g->joystick->player_index == player_index) return g;
    }
    return NULL;
}

SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *gamepad)
{
    if (sdloP_bad_gamepad(gamepad)) return 0;
    return SDL_SetError("Gamepad properties are not supported"), 0;
}

SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->instance_id : (sdloP_bad_gamepad(gamepad), 0);
}

const char *SDL_GetGamepadName(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->name : (sdloP_bad_gamepad(gamepad), NULL);
}

const char *SDL_GetGamepadPath(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->path : (sdloP_bad_gamepad(gamepad), NULL);
}

SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->gamepad_type : (sdloP_bad_gamepad(gamepad), SDL_GAMEPAD_TYPE_UNKNOWN);
}

SDL_GamepadType SDL_GetRealGamepadType(SDL_Gamepad *gamepad)
{
    return SDL_GetGamepadType(gamepad);
}

int SDL_GetGamepadPlayerIndex(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->player_index : (sdloP_bad_gamepad(gamepad), -1);
}

bool SDL_SetGamepadPlayerIndex(SDL_Gamepad *gamepad, int player_index)
{
    if (sdloP_bad_gamepad(gamepad)) return false;
    gamepad->joystick->player_index = player_index;
    return true;
}

Uint16 SDL_GetGamepadVendor(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->vendor : (sdloP_bad_gamepad(gamepad), 0);
}

Uint16 SDL_GetGamepadProduct(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->product : (sdloP_bad_gamepad(gamepad), 0);
}

Uint16 SDL_GetGamepadProductVersion(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->version : (sdloP_bad_gamepad(gamepad), 0);
}

Uint16 SDL_GetGamepadFirmwareVersion(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick->firmware : (sdloP_bad_gamepad(gamepad), 0);
}

const char *SDL_GetGamepadSerial(SDL_Gamepad *gamepad)
{
    if (sdloP_bad_gamepad(gamepad)) return NULL;
    return NULL;
}

Uint64 SDL_GetGamepadSteamHandle(SDL_Gamepad *gamepad)
{
    return sdloP_bad_gamepad(gamepad), 0;
}

SDL_JoystickConnectionState SDL_GetGamepadConnectionState(SDL_Gamepad *gamepad)
{
    if (!SDLOP_GamepadValid(gamepad)) return SDL_JOYSTICK_CONNECTION_INVALID;
    return gamepad->joystick->connected ? SDL_JOYSTICK_CONNECTION_WIRED : SDL_JOYSTICK_CONNECTION_UNKNOWN;
}

SDL_PowerState SDL_GetGamepadPowerInfo(SDL_Gamepad *gamepad, int *percent)
{
    if (percent) *percent = -1;
    if (!SDLOP_GamepadValid(gamepad)) return SDL_POWERSTATE_ERROR;
    return SDL_POWERSTATE_UNKNOWN;
}

bool SDL_GamepadConnected(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) && gamepad->joystick->connected;
}

SDL_Joystick *SDL_GetGamepadJoystick(SDL_Gamepad *gamepad)
{
    return SDLOP_GamepadValid(gamepad) ? gamepad->joystick : (sdloP_bad_gamepad(gamepad), NULL);
}

void SDL_SetGamepadEventsEnabled(bool enabled)
{
    gamepad_events_enabled = enabled;
}

bool SDL_GamepadEventsEnabled(void)
{
    return gamepad_events_enabled;
}

SDL_GamepadBinding **SDL_GetGamepadBindings(SDL_Gamepad *gamepad, int *count)
{
    if (count) *count = 0;
    if (sdloP_bad_gamepad(gamepad)) return NULL;
    return (SDL_GamepadBinding **)SDL_calloc(1, sizeof(SDL_GamepadBinding *));
}

void SDL_UpdateGamepads(void)
{
    SDLOP_JoystickPump();
}

bool SDL_GamepadHasAxis(SDL_Gamepad *gamepad, SDL_GamepadAxis axis)
{
    if (!SDLOP_GamepadValid(gamepad) || axis < 0 || axis >= SDL_GAMEPAD_AXIS_COUNT) return false;
    /* An axis driven from a button has no axis index (the table entry is 0xff)
     * but it is still present, which is the question this asks. */
    if (gamepad->joystick->gpad_axis_src[axis].source == (Uint8)SDLOP_GP_SOURCE_BUTTON) {
        return true;
    }
    return gamepad->joystick->gpad_axis[axis] != 0xff;
}

Sint16 SDL_GetGamepadAxis(SDL_Gamepad *gamepad, SDL_GamepadAxis axis)
{
    if (sdloP_bad_gamepad(gamepad)) return 0;
    if (axis < 0 || axis >= SDL_GAMEPAD_AXIS_COUNT) return SDL_InvalidParamError("axis"), 0;
    {
        Sint16 value;
        if (!sdloP_gamepad_axis_from_joystick(gamepad->joystick, axis, &value, true)) {
            return 0;
        }
        return value;
    }
}

bool SDL_GamepadHasButton(SDL_Gamepad *gamepad, SDL_GamepadButton button)
{
    if (!SDLOP_GamepadValid(gamepad) || button < 0 || button >= SDL_GAMEPAD_BUTTON_COUNT) return false;
    SDL_Joystick *j = gamepad->joystick;
    if (button == SDL_GAMEPAD_BUTTON_DPAD_UP || button == SDL_GAMEPAD_BUTTON_DPAD_DOWN ||
        button == SDL_GAMEPAD_BUTTON_DPAD_LEFT || button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT) {
        if (j->gpad_button_src[button].source == (Uint8)SDLOP_GP_SOURCE_BUTTON &&
            j->gpad_button[button] == 0xff) {
            return j->gpad_hat >= 0;
        }
        return true; /* explicitly bound, so present by construction */
    }
    /* Driven from an axis or a hat: present, though the table holds no button
     * index for it. */
    if (j->gpad_button_src[button].source == (Uint8)SDLOP_GP_SOURCE_AXIS ||
        j->gpad_button_src[button].source == (Uint8)SDLOP_GP_SOURCE_HAT) {
        return true;
    }
    return j->gpad_button[button] != 0xff;
}

bool SDL_GetGamepadButton(SDL_Gamepad *gamepad, SDL_GamepadButton button)
{
    if (sdloP_bad_gamepad(gamepad)) return false;
    if (button < 0 || button >= SDL_GAMEPAD_BUTTON_COUNT) return SDL_InvalidParamError("button"), false;
    SDL_Joystick *j = gamepad->joystick;
    static const struct { SDL_GamepadButton button; Uint8 bit; } dpad[] = {
        { SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_HAT_UP }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_HAT_DOWN },
        { SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_HAT_LEFT }, { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_HAT_RIGHT },
    };
    for (size_t i = 0; i < SDL_arraysize(dpad); ++i) {
        if (button == dpad[i].button) {
            /* Only while the built-in table still owns this direction; an
             * explicit dpup:h0.4 / dpup:a2 binding is answered below, so the
             * query and the events agree. */
            if (j->gpad_button_src[button].source != (Uint8)SDLOP_GP_SOURCE_BUTTON ||
                j->gpad_button[button] == 0xff) {
                break;
            }
            return j->gpad_hat >= 0 && (j->hats[j->gpad_hat] & dpad[i].bit) != 0;
        }
    }
    /* A button driven from an axis or a hat has no button index; derive it the
     * same way the event path does, so Has/Get and the events agree. */
    switch (j->gpad_button_src[button].source) {
    case SDLOP_GP_SOURCE_AXIS:
        {
            const int axis = j->gpad_button_src[button].from;
            if (axis >= 0 && axis < j->num_axes) {
                return j->axes[axis] > 0;
            }
            return false;
        }
    case SDLOP_GP_SOURCE_HAT:
        {
            const int hat = j->gpad_button_src[button].from;
            const int mask = j->gpad_button_src[button].mask;
            if (hat >= 0 && hat < j->num_hats) {
                return (j->hats[hat] & mask) != 0;
            }
            return false;
        }
    default:
        break;
    }
    {
        int index = j->gpad_button[button];
        return index != 0xff && index < j->num_buttons && j->buttons[index];
    }
}

SDL_GamepadButtonLabel SDL_GetGamepadButtonLabel(SDL_Gamepad *gamepad, SDL_GamepadButton button)
{
    if (!SDLOP_GamepadValid(gamepad)) return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
    return SDL_GetGamepadButtonLabelForType(gamepad->joystick->gamepad_type, button);
}

int SDL_GetNumGamepadTouchpads(SDL_Gamepad *gamepad)
{
    return sdloP_bad_gamepad(gamepad) ? 0 : SDLOP_JoystickNumTouchpads(gamepad->joystick);
}

int SDL_GetNumGamepadTouchpadFingers(SDL_Gamepad *gamepad, int touchpad)
{
    return sdloP_bad_gamepad(gamepad) ? 0 : SDLOP_JoystickNumTouchpadFingers(gamepad->joystick, touchpad);
}

bool SDL_GetGamepadTouchpadFinger(SDL_Gamepad *gamepad, int touchpad, int finger, bool *down, float *x, float *y, float *pressure)
{
    if (sdloP_bad_gamepad(gamepad)) {
        return false;
    }
    return SDLOP_JoystickTouchpadFinger(gamepad->joystick, touchpad, finger,
                                        down, x, y, pressure);
}

bool SDL_GamepadHasSensor(SDL_Gamepad *gamepad, SDL_SensorType type)
{
    if (sdloP_bad_gamepad(gamepad)) {
        return false;
    }
    return SDLOP_JoystickSensor(gamepad->joystick, type) != NULL;
}

bool SDL_SetGamepadSensorEnabled(SDL_Gamepad *gamepad, SDL_SensorType type, bool enabled)
{
    SDLop_JoystickSensorInfo *sensor;

    if (sdloP_bad_gamepad(gamepad)) {
        return false;
    }
    sensor = SDLOP_JoystickSensor(gamepad->joystick, type);
    if (!sensor) {
        /* SDL3 returns SDL_Unsupported() for a sensor the device does not
         * have, rather than a parameter error (SDL_gamepad.c:3867). */
        return SDL_Unsupported();
    }
    sensor->enabled = enabled;
    if (gamepad->joystick->virtual_device && gamepad->joystick->virtual_state &&
        gamepad->joystick->virtual_state->desc.SetSensorsEnabled) {
        /* A virtual device fills in its sensors only while asked to; this is
         * the only signal it gets, so it must be delivered. */
        gamepad->joystick->virtual_state->desc.SetSensorsEnabled(
            gamepad->joystick->virtual_state->desc.userdata, enabled);
    }
    return true;
}

bool SDL_GamepadSensorEnabled(SDL_Gamepad *gamepad, SDL_SensorType type)
{
    SDLop_JoystickSensorInfo *sensor;

    if (sdloP_bad_gamepad(gamepad)) {
        return false;
    }
    sensor = SDLOP_JoystickSensor(gamepad->joystick, type);
    return sensor ? sensor->enabled : false;
}

float SDL_GetGamepadSensorDataRate(SDL_Gamepad *gamepad, SDL_SensorType type)
{
    SDLop_JoystickSensorInfo *sensor;

    if (sdloP_bad_gamepad(gamepad)) {
        return 0.0f;
    }
    sensor = SDLOP_JoystickSensor(gamepad->joystick, type);
    return sensor ? sensor->rate : 0.0f;
}

bool SDL_GetGamepadSensorData(SDL_Gamepad *gamepad, SDL_SensorType type, float *data, int num_values)
{
    SDLop_JoystickSensorInfo *sensor;

    if (sdloP_bad_gamepad(gamepad) || !data) {
        return false;
    }
    sensor = SDLOP_JoystickSensor(gamepad->joystick, type);
    if (!sensor) {
        return SDL_Unsupported();
    }
    /* Before the first sample the values are zero, which is what SDL3's
     * calloc'd per-sensor storage gives as well; it does not fail. */
    num_values = num_values < (int)SDL_arraysize(sensor->data) ? num_values : (int)SDL_arraysize(sensor->data);
    if (num_values <= 0) {
        return true;
    }
    SDL_memcpy(data, sensor->data, (size_t)num_values * sizeof(*data));
    return true;
}

bool SDL_RumbleGamepad(SDL_Gamepad *gamepad, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble, Uint32 duration_ms)
{
    /* SDL3 delegates to the joystick (SDL_gamepad.c:4263), so triggers on a
     * gamepad handle and on the underlying joystick behave identically. */
    return SDL_RumbleJoystick(SDL_GetGamepadJoystick(gamepad),
                              low_frequency_rumble, high_frequency_rumble, duration_ms);
}

bool SDL_RumbleGamepadTriggers(SDL_Gamepad *gamepad, Uint16 left_rumble, Uint16 right_rumble, Uint32 duration_ms)
{
    return SDL_RumbleJoystickTriggers(SDL_GetGamepadJoystick(gamepad),
                                      left_rumble, right_rumble, duration_ms);
}

bool SDL_SetGamepadLED(SDL_Gamepad *gamepad, Uint8 red, Uint8 green, Uint8 blue)
{
    if (sdloP_bad_gamepad(gamepad)) {
        return false;
    }
    return SDL_SetJoystickLED(gamepad->joystick, red, green, blue);
}

bool SDL_SendGamepadEffect(SDL_Gamepad *gamepad, const void *data, int size)
{
    if (sdloP_bad_gamepad(gamepad)) {
        return false;
    }
    return SDL_SendJoystickEffect(gamepad->joystick, data, size);
}

void SDL_CloseGamepad(SDL_Gamepad *gamepad)
{
    if (!SDLOP_GamepadValid(gamepad)) return;
    SDL_Joystick *j = gamepad->joystick;
    if (gamepad->ref_count > 0) --gamepad->ref_count;
    if (j) {
        if (j->ref_count > 0) --j->ref_count;
        if (j->gamepad_refs > 0) --j->gamepad_refs;
    }
    if (gamepad->ref_count == 0) {
        SDL_Gamepad **link = &gamepads;
        while (*link && *link != gamepad) link = &(*link)->next;
        if (*link) *link = gamepad->next;
        gamepad->magic = 0;
        SDL_free(gamepad);
        if (j && j->ref_count == 0 && j->gamepad_refs == 0 && !j->connected) {
            sdloP_destroy_joystick(j);
        }
    }
}

const char *SDL_GetGamepadAppleSFSymbolsNameForButton(SDL_Gamepad *gamepad, SDL_GamepadButton button)
{
    (void)gamepad, (void)button;
    return NULL; /* Apple-only; stock Linux builds return NULL too */
}

const char *SDL_GetGamepadAppleSFSymbolsNameForAxis(SDL_Gamepad *gamepad, SDL_GamepadAxis axis)
{
    (void)gamepad, (void)axis;
    return NULL;
}
