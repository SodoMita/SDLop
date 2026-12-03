/*
  SDLop - internal joystick object model shared by the public API and the
  Linux evdev backend.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef sdloP_joystick_internal_h_
#define sdloP_joystick_internal_h_

#include <SDL3/SDL_events.h> /* SDL_EventType (SendDeviceEvent) */
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_joystick.h>

#define SDLOP_JOYSTICK_MAGIC 0x53444C4A /* "SDLJ" */
#define SDLOP_GAMEPAD_MAGIC  0x53444C47 /* "SDLG" */

typedef struct SDLop_JoystickAxisInfo
{
    Uint16 code;    /* evdev ABS_* code */
    int min, max;   /* from EVIOCGABS */
} SDLop_JoystickAxisInfo;

typedef struct SDLop_JoystickHatInfo
{
    Uint16 xcode;   /* evdev ABS_HATnX */
    Uint16 ycode;   /* evdev ABS_HATnY */
} SDLop_JoystickHatInfo;

typedef struct SDLop_JoystickDeviceDesc
{
    const char *name;
    const char *path;
    Uint16 bus;
    Uint16 vendor;
    Uint16 product;
    Uint16 version;
    Uint16 firmware;
    SDL_JoystickType type;
    bool is_gamepad;
    SDL_GamepadType gamepad_type;
    const SDLop_JoystickAxisInfo *axes;
    int num_axes;
    const Sint16 *axes_initial;
    const Uint16 *buttons;   /* evdev BTN_* codes */
    int num_buttons;
    const bool *buttons_initial;
    const SDLop_JoystickHatInfo *hats;
    int num_hats;
    const Uint8 *hats_initial;
    /* Sensors the device carries, announced once at add time. A gamepad's
     * accelerometer/gyro are ABS_X/Y/Z and ABS_RX/RY/RZ inside the same evdev
     * node as its sticks, not a separate device. */
    bool has_rumble;             /* device advertises FF_RUMBLE */
    bool has_trigger_rumble;     /* device can rumble its triggers separately */
    SDL_SensorType sensor_types[4];
    Uint16 sensor_codes[4][3];   /* evdev ABS code carrying each of the 3 values */
    int num_sensors;
    float sensor_rate;       /* Hz, or 0 if unknown */
} SDLop_JoystickDeviceDesc;

/* One sensor a joystick carries. SDL3 keeps three values per sensor
 * (SDL_JoystickSensorInfo in src/joystick/SDL_joystick_c.h); accelerometers
 * and gyroscopes both report x/y/z. */
typedef struct SDLop_JoystickSensorInfo
{
    SDL_SensorType type;
    bool enabled;
    float rate;          /* Hz; 0 when the device did not say */
    float data[3];
    bool have_data;
    Uint64 last_timestamp;
    /* For a backend that reads samples off an evdev-style axis: the input code
     * behind data[0..2], so the frame can be assembled without guessing which
     * axis list index a sensor axis would have had. */
    Uint16 codes[3];
} SDLop_JoystickSensorInfo;

/* The real SDL_Joystick object (opaque in the public headers). */
struct SDL_Joystick
{
    Uint32 magic;
    SDL_JoystickID instance_id;
    char *name;
    char *path;
    SDL_GUID guid;
    Uint16 vendor, product, version, firmware;
    Uint16 bus;
    SDL_JoystickType type;
    bool is_gamepad;
    SDL_GamepadType gamepad_type;
    int player_index;
    bool connected;
    bool virtual_device;
    int ref_count;       /* SDL_OpenJoystick() + one per open gamepad */
    int gamepad_refs;    /* open SDL_Gamepad handles using this joystick */

    int num_axes, num_buttons, num_hats, num_balls;
    Sint16 *axes;
    Sint16 *axes_initial;
    Uint16 *axis_codes;
    int *axis_min, *axis_max;
    bool *buttons;
    Uint16 *button_codes;
    Uint8 *hats;
    SDLop_JoystickHatInfo *hats_info;

    /* Sensors this device carries (SDL3's SDL_PrivateJoystickAddSensor). The
     * device announces them at open time; data only flows for a sensor while
     * it is enabled, which is what SDL_SetGamepadSensorEnabled() toggles. */
    int num_sensors;
    SDLop_JoystickSensorInfo *sensors;

    /* Generic evdev -> gamepad mapping (0xff = unmapped). */
    Uint8 gpad_axis[SDL_GAMEPAD_AXIS_COUNT];
    Uint8 gpad_button[SDL_GAMEPAD_BUTTON_COUNT];
    int gpad_hat;

    /* Force feedback, advertised by the backend at add time. Until a rumble is
     * actually requested nothing is allocated, so a pad with FF support costs
     * only these two flags. */
    bool has_rumble;
    bool has_trigger_rumble;

    void *driverdata;                 /* evdev device (SDLOP_EvdevJoystick *) */
    struct SDL_Joystick *next;
};

struct SDL_Gamepad
{
    Uint32 magic;
    SDL_Joystick *joystick;
    int ref_count;
    struct SDL_Gamepad *next;
};

/* Maximum fds exposed to SDL_WaitEventTimeout(): evdev devices plus one
 * inotify descriptor used for hotplug notification. */
#define SDLOP_JOYSTICK_MAX_WAIT_FDS 65

/* Lifecycle (called from SDLop_core.c / SDL_PumpEvents()). */
bool SDLOP_InitJoysticks(void);
void SDLOP_QuitJoysticks(void);
bool SDLOP_JoysticksInitialized(void);
void SDLOP_JoystickPump(void);        /* called from SDL_PumpEvents() */
int SDLOP_JoystickGetEventFDs(int *fds, int max_fds); /* devices + hotplug fd */

/* Backend -> core. */
SDL_Joystick *SDLOP_JoystickAddDevice(const SDLop_JoystickDeviceDesc *desc, void *driverdata);
void SDLOP_JoystickRemoveDevice(SDL_Joystick *joystick);
void SDLOP_JoystickQuitAllDevices(void);
bool SDLOP_JoystickValid(SDL_Joystick *joystick);
bool SDLOP_GamepadValid(SDL_Gamepad *gamepad);
SDL_Joystick *SDLOP_JoystickFromInstanceID(SDL_JoystickID instance_id);
void SDLOP_JoystickSendAxis(SDL_Joystick *joystick, Uint8 axis, Sint16 value);

/* Force feedback. A backend advertises it at add time and then plays a rumble
 * on request. `duration_ms` of 0 means "until stopped", per SDL3. */
void SDLOP_JoystickSetRumbleSupport(SDL_Joystick *joystick, bool has_rumble, bool has_trigger_rumble);
bool SDLOP_JoystickRumble(SDL_Joystick *joystick, Uint16 low_frequency, Uint16 high_frequency, Uint32 duration_ms);
bool SDLOP_JoystickRumbleTriggers(SDL_Joystick *joystick, Uint16 left, Uint16 right, Uint32 duration_ms);

/* Sensor support. A backend announces its sensors once, at add time, then
 * feeds samples in. Frame values are in SDL_Sensor units: m/s^2 for an
 * accelerometer, rad/s for a gyroscope -- see SDL_sensor.h. */
void SDLOP_JoystickAddSensor(SDL_Joystick *joystick, SDL_SensorType type, float rate);
void SDLOP_JoystickSendSensor(SDL_Joystick *joystick, SDL_SensorType type,
                              Uint64 sensor_timestamp, const float *data, int num_values);
SDLop_JoystickSensorInfo *SDLOP_JoystickSensor(SDL_Joystick *joystick, SDL_SensorType type);
void SDLOP_JoystickSendButton(SDL_Joystick *joystick, Uint8 button, bool down);
void SDLOP_JoystickSendHat(SDL_Joystick *joystick, Uint8 hat, Uint8 value);
void SDLOP_JoystickSendDeviceEvent(SDL_Joystick *joystick, SDL_EventType type);

/* Find the SDL index of an evdev code (-1 when unsupported). */
int SDLOP_JoystickAxisIndex(SDL_Joystick *joystick, Uint16 code);
int SDLOP_JoystickButtonIndex(SDL_Joystick *joystick, Uint16 code);
int SDLOP_JoystickHatIndex(SDL_Joystick *joystick, Uint16 code, bool *is_x);

/* GUID helper used by the evdev backend. */
SDL_GUID SDLOP_CreateJoystickGUID(Uint16 bus, Uint16 vendor, Uint16 product,
                                  Uint16 version, const char *name);

/* --- gamepad mapping database (src/SDL_gamepad_mapping.c) -------------- *
 * Priorities mirror SDL3's SDL_GamepadMappingPriority: a mapping loaded from
 * the environment or a hint should not be able to overrule one the app added
 * deliberately. Only the two that this tree can reach are named. */
#define SDLOP_GAMEPAD_MAPPING_PRIORITY_API     3
#define SDLOP_GAMEPAD_MAPPING_PRIORITY_BUILTIN 0

typedef struct SDLop_GamepadMapping SDLop_GamepadMapping;

/* The mapping string synthesised from a live joystick's own capabilities
 * (src/SDL_joystick.c). Caller frees. */
char *SDLOP_GamepadMappingString(SDL_Joystick *joystick);

/* The connected joystick whose GUID matches, or NULL. The joystick list is
 * private to src/SDL_joystick.c, so the mapping table asks through this rather
 * than reaching for the global. */
SDL_Joystick *SDLOP_JoystickForGUID(SDL_GUID guid);

SDLop_GamepadMapping *SDLOP_GamepadMappingForGUID(SDL_GUID guid);
const char *SDLOP_GamepadMappingText(SDLop_GamepadMapping *mapping);
void SDLOP_GamepadMappingsQuit(void);

#endif /* sdloP_joystick_internal_h_ */
