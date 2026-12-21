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
SDLOP_MUTEX_T joystick_lock;
SDLOP_ONCE_T joystick_lock_once = SDLOP_ONCE_INIT;

void joystick_lock_init(void)
{
    SDLOP_MUTEX_INIT_RECURSIVE(&joystick_lock);
}
bool joystick_events_enabled = true;
bool gamepad_events_enabled = true;

/* With no device there is no valid instance ID. Lookups and per-ID queries
 * (*ForID, *FromID, *FromPlayerIndex) just return the neutral value and
 * leave the error state alone, so an app that checks SDL_GetError() after a
 * "no controllers" query sees nothing. Only real operations (open, set
 * mapping) fail with an error. */
bool no_joystick(SDL_JoystickID instance_id)
{
    if (instance_id == 0) {
        return SDL_InvalidParamError("instance_id");
    }
    return SDL_SetError("Joystick %" SDL_PRIu32 " not found", instance_id);
}

bool no_gamepad(SDL_JoystickID instance_id)
{
    if (instance_id == 0) {
        return SDL_InvalidParamError("instance_id");
    }
    return SDL_SetError("Gamepad %" SDL_PRIu32 " not found", instance_id);
}

SDL_GUID zero_guid(void)
{
    SDL_GUID guid;
    memset(&guid, 0, sizeof(guid));
    return guid;
}


/* ------------------------------------------------------------------ */
/* Real joystick / gamepad objects                                     */
/* ------------------------------------------------------------------ */

SDL_Joystick *joysticks;
SDL_Gamepad *gamepads;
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
void sdloP_free_virtual_state(SDLop_VirtualJoystickState *vs);

void sdloP_destroy_joystick(SDL_Joystick *joystick)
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

void sdloP_release_joystick(SDL_Joystick *joystick)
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

SDL_Gamepad *sdloP_gamepad_from_joystick(SDL_Joystick *joystick)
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
Sint16 sdloP_invert_axis_value(int gpad_axis, Sint16 out)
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
void sdloP_apply_stored_mapping(SDL_Joystick *j)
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

void sdloP_setup_gamepad(SDL_Joystick *j)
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
