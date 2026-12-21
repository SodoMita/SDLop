/*
  SDLop - gamepad API (SDL_gamepad.h), split from SDL_joystick.c:
  SDL3 keeps these in src/joystick/SDL_gamepad.c for the same reason -
  the two halves change for different reasons and compile separately.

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
