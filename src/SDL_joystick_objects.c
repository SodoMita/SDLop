/* SDLop - real joystick/gamepad objects (lifecycle + state), split from SDL_joystick.c (SDL3 layout). Zlib license, see LICENSE. */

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
/* Real joystick / gamepad objects                                     */
/* ------------------------------------------------------------------ */

SDL_Joystick *SDLOP_joysticks;
SDL_Gamepad *SDLOP_gamepads;
static SDL_JoystickID next_instance_id = 1;
static int next_player_index;

static void sdloP_destroy_gamepad(SDL_Gamepad *gamepad)
{
    if (!gamepad) {
        return;
    }
    SDL_Gamepad **link = &SDLOP_gamepads;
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

 void SDLOP_destroy_joystick(SDL_Joystick *joystick)
{
    if (!joystick) {
        return;
    }
    SDL_Joystick **link = &SDLOP_joysticks;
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
        SDLOP_free_virtual_state(joystick->virtual_state);
    }
    SDL_free(joystick);
}

 void SDLOP_release_joystick(SDL_Joystick *joystick)
{
    if (!joystick) {
        return;
    }
    if (joystick->ref_count > 0) {
        --joystick->ref_count;
    }
    if (joystick->ref_count == 0 && joystick->gamepad_refs == 0 && !joystick->connected) {
        SDLOP_destroy_joystick(joystick);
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
    for (SDL_Joystick *j = SDLOP_joysticks; j; j = j->next) {
        if (j->instance_id == instance_id) {
            return j;
        }
    }
    return NULL;
}

 SDL_Gamepad *SDLOP_gamepad_from_joystick(SDL_Joystick *joystick)
{
    for (SDL_Gamepad *g = SDLOP_gamepads; g; g = g->next) {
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
 void SDLOP_apply_stored_mapping(SDL_Joystick *j)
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

 void SDLOP_setup_gamepad(SDL_Joystick *j)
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
    SDLOP_apply_stored_mapping(j);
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
    SDLOP_setup_gamepad(j);
    j->driverdata = driverdata;

    SDL_LockJoysticks();
    j->next = SDLOP_joysticks;
    SDLOP_joysticks = j;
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
    SDL_Joystick **link = &SDLOP_joysticks;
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
        SDLOP_destroy_joystick(joystick);
    }
}

void SDLOP_JoystickQuitAllDevices(void)
{
    SDL_LockJoysticks();
    while (SDLOP_gamepads) {
        sdloP_destroy_gamepad(SDLOP_gamepads);
    }
    while (SDLOP_joysticks) {
        SDL_Joystick *j = SDLOP_joysticks;
        SDLOP_joysticks = j->next;
        j->connected = false;
        SDLOP_destroy_joystick(j);
    }
    next_instance_id = 1;
    next_player_index = 0;
    SDL_UnlockJoysticks();
}

 void SDLOP_push_input(SDL_Event *event)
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
 bool SDLOP_gamepad_axis_from_joystick(SDL_Joystick *j, int g, Sint16 *out, bool clamp_half)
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
            SDLOP_push_input(&ev);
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
            SDLOP_push_input(&ev);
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
    if (SDLOP_joystick_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.jaxis.type = SDL_EVENT_JOYSTICK_AXIS_MOTION;
        ev.jaxis.which = joystick->instance_id;
        ev.jaxis.axis = axis;
        ev.jaxis.value = value;
        SDLOP_push_input(&ev);
    }
    if (joystick->is_gamepad && SDLOP_gamepad_events_enabled) {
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
                SDLOP_push_input(&ev);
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
    if (joystick->is_gamepad && SDLOP_gamepad_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.gtouchpad.type = type;
        ev.gtouchpad.which = joystick->instance_id;
        ev.gtouchpad.touchpad = (Sint8)touchpad;
        ev.gtouchpad.finger = (Sint8)finger;
        ev.gtouchpad.x = x;
        ev.gtouchpad.y = y;
        ev.gtouchpad.pressure = pressure;
        SDLOP_push_input(&ev);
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

    if (sensor->enabled && SDLOP_gamepad_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.gsensor.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
        ev.gsensor.which = joystick->instance_id;
        ev.gsensor.sensor = type;
        ev.gsensor.sensor_timestamp = sensor_timestamp;
        for (int i = 0; i < n; ++i) {
            ev.gsensor.data[i] = data[i];
        }
        SDLOP_push_input(&ev);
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
    if (SDLOP_joystick_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.jbutton.type = down ? SDL_EVENT_JOYSTICK_BUTTON_DOWN : SDL_EVENT_JOYSTICK_BUTTON_UP;
        ev.jbutton.which = joystick->instance_id;
        ev.jbutton.button = button;
        ev.jbutton.down = down;
        SDLOP_push_input(&ev);
    }
    if (joystick->is_gamepad && SDLOP_gamepad_events_enabled) {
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
                SDLOP_push_input(&ev);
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
    if (SDLOP_joystick_events_enabled) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.jhat.type = SDL_EVENT_JOYSTICK_HAT_MOTION;
        ev.jhat.which = joystick->instance_id;
        ev.jhat.hat = hat;
        ev.jhat.value = value;
        SDLOP_push_input(&ev);
    }
    if (joystick->is_gamepad && SDLOP_gamepad_events_enabled && hat == (Uint8)joystick->gpad_hat) {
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
                SDLOP_push_input(&ev);
            }
        }
    }
    /* Buttons a mapping bound to a *hat* ("dpup:h0.4"): one hat bit is one
     * button. The loop above covers only the four directions of the default
     * hat, so an explicit binding like this one answered SDL_GetGamepadButton()
     * correctly while emitting nothing. */
    if (joystick->is_gamepad && SDLOP_gamepad_events_enabled) {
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
                SDLOP_push_input(&ev);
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
    SDLOP_push_input(&ev);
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

 bool SDLOP_bad_joystick(SDL_Joystick *joystick)
{
    if (!SDLOP_JoystickValid(joystick)) {
        SDL_InvalidParamError("joystick");
        return true;
    }
    return false;
}

 bool SDLOP_bad_gamepad(SDL_Gamepad *gamepad)
{
    if (!SDLOP_GamepadValid(gamepad)) {
        SDL_InvalidParamError("gamepad");
        return true;
    }
    return false;
}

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

