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
#include "sdlop_platform.h" /* SDLOP_MUTEX_T / SDLOP_ONCE_T (shared lock below) */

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
    /* A virtual device has no evdev codes to copy. With this set, the add path
     * fills axis_codes/button_codes with identity codes (0,1,2,...) so the code
     * that maps evdev codes to gamepad axes has something to walk. */
    bool identity_codes;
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

/* Per-joystick touchpad state: how many fingers the touchpad accepts and the
 * current state of each. SDL reports a touchpad as a whole, so the finger
 * array is indexed [touchpad][finger] through `fingers`. */
typedef struct SDLop_JoystickTouchpad
{
    int num_fingers;
    struct SDLop_TouchpadFinger {
        bool down;
        float x, y, pressure;
    } *fingers;
} SDLop_JoystickTouchpad;

/* Everything that exists only for a virtual joystick. */
typedef struct SDLop_VirtualJoystickState
{
    SDL_VirtualJoystickDesc desc;      /* the caller's description, copied */
    SDL_VirtualJoystickTouchpadDesc *touchpads;
    SDL_VirtualJoystickSensorDesc *sensor_descs;
    SDLop_JoystickTouchpad *pad_state; /* num_touchpads entries */
    int num_touchpads;
} SDLop_VirtualJoystickState;

/* A backend's own rumble transport for one device. Declared here because
 * struct SDL_Joystick stores them. */
typedef bool (*SDLop_JoystickRumbleFn)(SDL_Joystick *, Uint16, Uint16, Uint32);
/* The lightbar. Separate from the effect transport below: SDL_SetJoystickLED()
 * and SDL_SendGamepadEffect() are different APIs, and a backend that read one
 * as the other would turn a three-byte effect packet into a colour change. */
typedef bool (*SDLop_JoystickLEDFn)(SDL_Joystick *, Uint8, Uint8, Uint8);
/* SDL_SendGamepadEffect(): a raw backend effects struct, verbatim. */
typedef bool (*SDLop_JoystickEffectFn)(SDL_Joystick *, const void *, int);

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

    /* Touchpads, announced at add time by whichever backend can see them. NULL
     * for every evdev device today, so SDL_GetNumGamepadTouchpads() returns 0
     * there without a special case. */
    int num_touchpads;
    SDLop_JoystickTouchpad *touchpads;

    /* Generic evdev -> gamepad mapping (0xff = unmapped). */
    Uint8 gpad_axis[SDL_GAMEPAD_AXIS_COUNT];
    Uint8 gpad_button[SDL_GAMEPAD_BUTTON_COUNT];
    int gpad_hat;

    /* How the *raw* input is turned into a gamepad control when a stored
     * mapping asked for something other than the 1:1 default. Indexed by
     * gamepad axis/button; 0 is "nothing special". A mapping of `lefttrigger`
     * to a button sets source=AXIS_FROM_BUTTON here; an inverted axis sets
     * invert; a half-axis sets half. Kept beside the tables because the event
     * path needs it and re-parsing the mapping string there would be absurd. */
    struct {
        Uint8 source;   /* SDLOP_GP_SOURCE_* */
        Uint8 invert;
        /* Where the value comes from when source is not an axis index in
         * gpad_axis[]: the button number for a button-driven axis, or the axis
         * index for an axis->button binding. These were one field until a
         * button index of 1 or 2 was then read back as "positive/negative
         * half", which clamped a digital source instead of deflecting it. */
        Uint8 from;
        Uint8 half;     /* SDLOP_GP_HALF_*: which side of a centred axis */
        /* Last value delivered from the button path, so the push happens on an
         * edge rather than on every call: the event queue does not filter an
         * unchanged axis motion. */
        Sint16 last_from_button;
    } gpad_axis_src[SDL_GAMEPAD_AXIS_COUNT];
    struct {
        Uint8 source;
        Uint8 from;     /* hat number, or axis index for an axis->button */
        Uint8 mask;     /* hat bit, for a hat-driven button */
    } gpad_button_src[SDL_GAMEPAD_BUTTON_COUNT];
    /* Last press state delivered for a button driven from an axis, so the
     * button event is emitted once per edge rather than on every axis move. */
    bool gpad_button_edge[SDL_GAMEPAD_BUTTON_COUNT];

    /* Force feedback, advertised by the backend at add time. Until a rumble is
     * actually requested nothing is allocated, so a pad with FF support costs
     * only these two flags. */
    bool has_rumble;
    bool has_trigger_rumble;

    /* Virtual (SDL_AttachVirtualJoystick) devices. A virtual device is a real
     * SDL_Joystick driven from the application side rather than a device node:
     * it carries the description it was created from, and its state is pushed
     * in by the caller instead of read from evdev. Kept to one pointer so a
     * physical joystick pays nothing. */
    struct SDLop_VirtualJoystickState *virtual_state;

    /* Optional per-device rumble/effect transport, installed by a backend that
     * cannot use the global evdev one (the hidraw backend, whose pads have had
     * their evdev node taken away). NULL for every other device. */
    SDLop_JoystickRumbleFn device_rumble;
    SDLop_JoystickLEDFn device_led;
    SDLop_JoystickEffectFn device_effect;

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

/* Shared state and helpers across the split joystick TUs
 * (SDL_joystick.c, SDL_joystick_input.c, SDL_joystick_api.c, SDL_gamepad.c). */
extern SDLOP_MUTEX_T joystick_lock;
extern SDLOP_ONCE_T joystick_lock_once;
extern bool joystick_events_enabled;
extern bool gamepad_events_enabled;
extern SDL_Joystick *joysticks;
extern SDL_Gamepad *gamepads;
void joystick_lock_init(void);
Sint16 sdloP_invert_axis_value(int gpad_axis, Sint16 out);
extern bool (*sdlop_joystick_rumble_impl)(SDL_Joystick *, Uint16, Uint16, Uint32);
extern bool (*sdlop_joystick_rumble_triggers_impl)(SDL_Joystick *, Uint16, Uint16, Uint32);
bool no_joystick(SDL_JoystickID instance_id);
bool no_gamepad(SDL_JoystickID instance_id);
SDL_GUID zero_guid(void);
void sdloP_destroy_joystick(SDL_Joystick *joystick);
void sdloP_release_joystick(SDL_Joystick *joystick);
SDL_Gamepad *sdloP_gamepad_from_joystick(SDL_Joystick *joystick);
void sdloP_apply_stored_mapping(SDL_Joystick *j);
void sdloP_setup_gamepad(SDL_Joystick *j);
void sdloP_push_input(SDL_Event *event);
bool sdloP_gamepad_axis_from_joystick(SDL_Joystick *j, int g, Sint16 *out, bool clamp_half);
bool sdloP_bad_joystick(SDL_Joystick *joystick);
bool sdloP_bad_gamepad(SDL_Gamepad *gamepad);
void sdloP_free_virtual_state(SDLop_VirtualJoystickState *vs);
SDL_Joystick *sdloP_gamepad_joystick(SDL_JoystickID instance_id);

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

/* A function a backend can install on one device, so two backends can drive
 * two kinds of device at once. The evdev one is still reached through
 * sdlop_joystick_rumble_impl; this is for a device whose transport can be
 * neither evdev nor that global -- the hidraw backend, whose pads have already
 * had their evdev node taken away and so must rumble over HID. */
void SDLOP_JoystickSetRumbleDevice(SDL_Joystick *joystick, SDLop_JoystickRumbleFn rumble,
                                   SDLop_JoystickLEDFn led, SDLop_JoystickEffectFn effect);
bool SDLOP_JoystickHasDeviceRumble(SDL_Joystick *joystick);

/* Backend registration used by SDLop_core.c. A backend that returns false from
 * Init leaves the subsystem to the others. */
bool SDLOP_HidrawInit(void);
void SDLOP_HidrawQuit(void);
bool SDLOP_HidrawInitialized(void);
void SDLOP_HidrawPump(void);
int SDLOP_HidrawGetEventFDs(int *fds, int max_fds);
SDL_Joystick *SDLOP_HidrawCreateJoystick(void *driverdata, const char *name,
                                         Uint16 vendor, Uint16 product, Uint16 bus);

/* Sensor support. A backend announces its sensors once, at add time, then
 * feeds samples in. Frame values are in SDL_Sensor units: m/s^2 for an
 * accelerometer, rad/s for a gyroscope -- see SDL_sensor.h. */
/* Returns the sensor that now holds `type`, or NULL if it could not be added.
 * Callers that fill in axis codes must use the returned pointer rather than an
 * index into joystick->sensors. */
SDLop_JoystickSensorInfo *SDLOP_JoystickAddSensor(SDL_Joystick *joystick, SDL_SensorType type, float rate);
void SDLOP_JoystickSendSensor(SDL_Joystick *joystick, SDL_SensorType type,
                              Uint64 sensor_timestamp, const float *data, int num_values);
SDLop_JoystickSensorInfo *SDLOP_JoystickSensor(SDL_Joystick *joystick, SDL_SensorType type);
void SDLOP_JoystickSendButton(SDL_Joystick *joystick, Uint8 button, bool down);
void SDLOP_JoystickSendHat(SDL_Joystick *joystick, Uint8 hat, Uint8 value);
void SDLOP_JoystickSendDeviceEvent(SDL_Joystick *joystick, SDL_EventType type);

/* Touchpads. A backend (or a virtual device) announces them at add time and
 * updates individual fingers afterwards. SDL_GetNumGamepadTouchpads() and the
 * finger accessors read the resulting state, so a device with no touchpad --
 * every evdev one today -- reports 0 exactly as it did before. */
void SDLOP_JoystickAddTouchpad(SDL_Joystick *joystick, int num_fingers);
void SDLOP_JoystickSendTouchpadFinger(SDL_Joystick *joystick, int touchpad, int finger,
                                      bool down, float x, float y, float pressure);
int SDLOP_JoystickNumTouchpads(SDL_Joystick *joystick);
int SDLOP_JoystickNumTouchpadFingers(SDL_Joystick *joystick, int touchpad);
bool SDLOP_JoystickTouchpadFinger(SDL_Joystick *joystick, int touchpad, int finger,
                                  bool *down, float *x, float *y, float *pressure);

/* LED and raw effects. Both are optional capabilities: a backend that supports
 * them installs a callback, and the public functions report SDL_Unsupported()
 * when none is installed, which is what every evdev device does today. */
bool SDLOP_JoystickSetLED(SDL_Joystick *joystick, Uint8 red, Uint8 green, Uint8 blue);
bool SDLOP_JoystickSendEffect(SDL_Joystick *joystick, const void *data, int size);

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
/* Which side of centre a half-axis binding ("+a4" / "-a4") follows. A control
 * bound to one side sits at 0 while the axis is on the other, the way a
 * physical trigger does. */
#define SDLOP_GP_HALF_NONE     0
#define SDLOP_GP_HALF_POSITIVE 1
#define SDLOP_GP_HALF_NEGATIVE 2

/* What a mapping binding points at (SDL3's a<N> / b<N> / h<N>.<M>). */
#define SDLOP_GP_SOURCE_NONE   0xff
#define SDLOP_GP_SOURCE_AXIS   0
#define SDLOP_GP_SOURCE_BUTTON 1
#define SDLOP_GP_SOURCE_HAT    2

const char *SDLOP_GamepadMappingText(SDLop_GamepadMapping *mapping);

/* Ask what a stored mapping binds one axis or button to. Returns false when the
 * mapping does not name it. kind is one of SDLOP_GP_SOURCE_*. */
bool SDLOP_GamepadMappingLookup(SDLop_GamepadMapping *mapping, bool is_axis,
                                int control, int *kind, int *index,
                                int *hat_mask, bool *inverted, int *half);

/* Re-run mapping setup on every connected gamepad, after the table changes.
 * Skips virtual devices: their control tables come from the description's
 * masks, which this function cannot rebuild. */
void SDLOP_RefreshGamepadMappings(void);
void SDLOP_GamepadMappingsQuit(void);

#endif /* sdloP_joystick_internal_h_ */
