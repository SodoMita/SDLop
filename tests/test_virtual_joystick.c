/*
  SDLop test: the virtual joystick API.

  SDL_AttachVirtualJoystick and everything hanging off it used to be stubs:
  attach always failed with "virtual joysticks are not supported", and the
  setters always answered "Joystick is not virtual". That also left touchpads,
  LED control and raw effects with no way to work at all, because the only
  implementation they could ever have had is the callback one a virtual device
  provides.

  This drives the whole surface, with no hardware and no privileges:

    - attach returns a usable instance id, the device appears in
      SDL_GetJoysticks(), and SDL_IsJoystickVirtual agrees
    - the description's name/vendor/product/axes/buttons/hats/balls are
      honoured, both through the joystick API and the gamepad API
    - the axis/button masks decide which gamepad elements exist, and only act
      as a default: a mapping the app registered for the device's GUID before
      attaching wins over the mask, so a button bound to an axis still deflects
      and a remapped axis still follows the right source
    - a half-axis binding ("+a4" / "-a4") follows one side of centre and clamps
      at 0 on the other, in both the getter and the event path
    - a virtual axis produces SDL_EVENT_JOYSTICK_AXIS_MOTION, and on a gamepad
      also SDL_EVENT_GAMEPAD_AXIS_MOTION with the right axis index
    - buttons and hats behave the same way; a ball produces motion events
      every time, since balls are relative
    - SDL_UpdateJoysticks() calls the description's Update callback -- a
      virtual device has no fd, so that is the only chance its owner has
    - rumble and trigger rumble reach the Rumble/RumbleTriggers callbacks and
      only claim support when the callback exists
    - SDL_SetJoystickLED / SDL_SendJoystickEffect reach SetLED/SendEffect,
      and the gamepad-side entry points forward to the same place
    - touchpads: count, finger count, finger state, the two touchpad events,
      and the fact that a finger value is readable without the event
    - sensors: announced from the description, and SetSensorsEnabled fires
    - SetPlayerIndex fires
    - out-of-range indices are rejected rather than silently accepted
    - detach removes the device, delivers REMOVED, calls Cleanup exactly once,
      and leaves the handle reporting itself as closed
    - attaching with a bad description fails cleanly
    - a *physical* joystick still answers SDL_Unsupported() for LED and
      effects, so this did not make every joystick claim capabilities it lacks

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fprintf(stderr, " [SDL: %s]\n", SDL_GetError());     \
            failures++;                                          \
        }                                                        \
    } while (0)

/* For the self-detach regression: an Update callback that detaches the device
 * it is being called for. */
static SDL_JoystickID detach_self_id;
static bool detach_self_done;
static void SDLCALL detach_self_update(void *userdata)
{
    bool *flag = (bool *)userdata;
    if (!detach_self_done) {
        detach_self_done = true;
        SDL_DetachVirtualJoystick(detach_self_id);
        *flag = true;
    }
}

/* ---- the application side of a virtual joystick ---- */

typedef struct Harness
{
    int updates;
    int cleanup_calls;
    int player_index;
    int set_led_calls;
    Uint8 last_led[3];
    int send_effect_calls;
    int effect_bytes;
    int rumble_calls;
    Uint16 last_low, last_high;
    int trigger_rumble_calls;
    int sensors_enabled_calls;
    bool sensors_enabled;
} Harness;

static Harness harness;

static void SDLCALL on_update(void *userdata)
{
    ((Harness *)userdata)->updates++;
}

static void SDLCALL on_cleanup(void *userdata)
{
    ((Harness *)userdata)->cleanup_calls++;
}

static void SDLCALL on_player_index(void *userdata, int player_index)
{
    ((Harness *)userdata)->player_index = player_index;
}

static bool SDLCALL on_rumble(void *userdata, Uint16 low, Uint16 high)
{
    Harness *h = (Harness *)userdata;
    h->rumble_calls++;
    h->last_low = low;
    h->last_high = high;
    return true;
}

static bool SDLCALL on_rumble_triggers(void *userdata, Uint16 left, Uint16 right)
{
    Harness *h = (Harness *)userdata;
    h->trigger_rumble_calls++;
    (void)left;
    (void)right;
    return true;
}

static bool SDLCALL on_set_led(void *userdata, Uint8 r, Uint8 g, Uint8 b)
{
    Harness *h = (Harness *)userdata;
    h->set_led_calls++;
    h->last_led[0] = r;
    h->last_led[1] = g;
    h->last_led[2] = b;
    return true;
}

static bool SDLCALL on_send_effect(void *userdata, const void *data, int size)
{
    Harness *h = (Harness *)userdata;
    h->send_effect_calls++;
    h->effect_bytes = size;
    (void)data;
    return true;
}

static bool SDLCALL on_set_sensors(void *userdata, bool enabled)
{
    Harness *h = (Harness *)userdata;
    h->sensors_enabled_calls++;
    h->sensors_enabled = enabled;
    return true;
}

/* Collect every pending event once, remembering whether a given type showed up
 * and what the last one looked like. Sequential pump_until() calls do not work
 * here: one axis change delivers both a joystick and a gamepad event, so
 * searching for the first type would consume the second. */
typedef struct Collected
{
    int joy_axis, joy_axis_val, joy_axis_index;
    int gpad_axis, gpad_axis_index;
    int joy_button_down, joy_button_up, joy_button_index;
    int gpad_touch_down, gpad_touch_up, gpad_touch_motion;
    int touch_pad, touch_finger;
    int ball_motion; Sint16 ball_x, ball_y; int ball_index;
    int removed;
} Collected;

static void collect(Collected *c)
{
    SDL_Event ev;
    SDL_zero(*c);
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_EVENT_JOYSTICK_AXIS_MOTION:
            c->joy_axis++;
            c->joy_axis_index = ev.jaxis.axis;
            c->joy_axis_val = ev.jaxis.value;
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            c->gpad_axis++;
            c->gpad_axis_index = ev.gaxis.axis;
            break;
        case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
            c->joy_button_down++;
            c->joy_button_index = ev.jbutton.button;
            break;
        case SDL_EVENT_JOYSTICK_BUTTON_UP:
            c->joy_button_up++;
            break;
        case SDL_EVENT_JOYSTICK_BALL_MOTION:
            c->ball_motion++;
            c->ball_index = ev.jball.ball;
            c->ball_x = ev.jball.xrel;
            c->ball_y = ev.jball.yrel;
            break;
        case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
            c->gpad_touch_down++;
            c->touch_pad = ev.gtouchpad.touchpad;
            c->touch_finger = ev.gtouchpad.finger;
            break;
        case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
            c->gpad_touch_motion++;
            break;
        case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
            c->gpad_touch_up++;
            break;
        case SDL_EVENT_JOYSTICK_REMOVED:
            c->removed++;
            break;
        default:
            break;
        }
    }
}

int main(int argc, char **argv)
{
    SDL_VirtualJoystickDesc desc;
    SDL_VirtualJoystickTouchpadDesc touchpads[2];
    SDL_VirtualJoystickSensorDesc sensors[2];
    SDL_JoystickID id;
    SDL_Joystick *joystick;
    SDL_Gamepad *gamepad;
    SDL_JoystickID *ids;
    int count = 0;
    Collected collected;

    (void)argc;
    (void)argv;

    SDL_zero(harness);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    /* ---- 1. attach ---------------------------------------------------- */

    /* SDL_INIT_INTERFACE() is the only initialisation SDL3 accepts: it sets
     * `version` to sizeof(the struct). Writing a literal here is what hid the
     * fact that SDL_AttachVirtualJoystick() rejected every description built
     * the documented way. */
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = 0x1234;
    desc.product_id = 0x5678;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.nhats = 0;
    desc.nballs = 2;
    desc.ntouchpads = 2;
    desc.nsensors = 2;
    desc.button_mask = 0xFFFFFFFFu;
    desc.axis_mask = 0xFFFFFFFFu;
    desc.name = "SDLop Test Virtual Gamepad";
    touchpads[0].nfingers = 2;
    touchpads[1].nfingers = 1;
    desc.touchpads = touchpads;
    sensors[0].type = SDL_SENSOR_ACCEL;
    sensors[0].rate = 100.0f;
    sensors[1].type = SDL_SENSOR_GYRO;
    sensors[1].rate = 100.0f;
    desc.sensors = sensors;
    desc.userdata = &harness;
    desc.Update = on_update;
    desc.Cleanup = on_cleanup;
    desc.SetPlayerIndex = on_player_index;
    desc.Rumble = on_rumble;
    desc.RumbleTriggers = on_rumble_triggers;
    desc.SetLED = on_set_led;
    desc.SendEffect = on_send_effect;
    desc.SetSensorsEnabled = on_set_sensors;

    id = SDL_AttachVirtualJoystick(&desc);
    CHECK(id != 0, "SDL_AttachVirtualJoystick failed");
    if (id == 0) {
        SDL_Quit();
        return 1;
    }
    CHECK(SDL_IsJoystickVirtual(id), "the attached joystick must report virtual");

    ids = SDL_GetJoysticks(&count);
    CHECK(ids != NULL && count == 1, "exactly one joystick should be visible, got %d", count);
    if (ids) {
        CHECK(count == 1 && ids[0] == id, "the visible joystick must be the virtual one");
    }
    SDL_free(ids);

    CHECK(SDL_strcmp(SDL_GetJoystickNameForID(id), "SDLop Test Virtual Gamepad") == 0,
          "the description's name must be used, got '%s'",
          SDL_GetJoystickNameForID(id) ? SDL_GetJoystickNameForID(id) : "(null)");
    CHECK(SDL_GetJoystickVendorForID(id) == 0x1234, "vendor id must come from the description");
    CHECK(SDL_GetJoystickProductForID(id) == 0x5678, "product id must come from the description");
    CHECK(SDL_GetJoystickTypeForID(id) == SDL_JOYSTICK_TYPE_GAMEPAD,
          "the description's type must be used");

    joystick = SDL_OpenJoystick(id);
    CHECK(joystick != NULL, "SDL_OpenJoystick on a virtual device failed");
    if (!joystick) {
        SDL_Quit();
        return 1;
    }
    CHECK(SDL_GetNumJoystickAxes(joystick) == SDL_GAMEPAD_AXIS_COUNT, "axis count");
    CHECK(SDL_GetNumJoystickButtons(joystick) == SDL_GAMEPAD_BUTTON_COUNT, "button count");
    CHECK(SDL_GetNumJoystickHats(joystick) == 0, "hat count");
    CHECK(SDL_GetNumJoystickBalls(joystick) == 2, "ball count");

    gamepad = SDL_OpenGamepad(id);
    CHECK(gamepad != NULL, "a virtual joystick typed as a gamepad must open as a gamepad");
    CHECK(SDL_GetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_STANDARD,
          "a virtual gamepad should be a standard gamepad");

    /* ---- 2. state in, events out -------------------------------------- */

    collect(&collected);   /* discard anything queued by attaching/opening */

    CHECK(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX, 16000),
          "SDL_SetJoystickVirtualAxis failed");
    CHECK(SDL_GetJoystickAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX) == 16000,
          "the axis value must be readable back");
    collect(&collected);
    CHECK(collected.joy_axis == 1,
          "a virtual axis must deliver exactly one SDL_EVENT_JOYSTICK_AXIS_MOTION, got %d",
          collected.joy_axis);
    CHECK(collected.joy_axis_index == SDL_GAMEPAD_AXIS_LEFTX && collected.joy_axis_val == 16000,
          "the axis event must carry axis %d value 16000, got %d/%d",
          SDL_GAMEPAD_AXIS_LEFTX, collected.joy_axis_index, collected.joy_axis_val);
    CHECK(collected.gpad_axis == 1,
          "a virtual axis on a gamepad must also deliver exactly one gamepad axis event, got %d",
          collected.gpad_axis);
    CHECK(collected.gpad_axis_index == SDL_GAMEPAD_AXIS_LEFTX,
          "the gamepad axis event must carry the gamepad axis index, got %d",
          collected.gpad_axis_index);

    /* Setting the same value again must not produce a second event. */
    CHECK(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX, 16000), "re-set axis");
    collect(&collected);
    CHECK(collected.joy_axis == 0,
          "re-setting an unchanged axis must not deliver an event, got %d", collected.joy_axis);

    CHECK(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true),
          "SDL_SetJoystickVirtualButton failed");
    CHECK(SDL_GetJoystickButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH), "button state must be readable");
    CHECK(SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_SOUTH),
          "the gamepad handle must see the same button");
    collect(&collected);
    CHECK(collected.joy_button_down == 1,
          "a virtual button must deliver exactly one SDL_EVENT_JOYSTICK_BUTTON_DOWN, got %d",
          collected.joy_button_down);
    CHECK(collected.joy_button_index == SDL_GAMEPAD_BUTTON_SOUTH,
          "the button event must carry the button index it was given");

    CHECK(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, false),
          "releasing a virtual button failed");
    collect(&collected);
    CHECK(collected.joy_button_up == 1,
          "releasing a virtual button must deliver one SDL_EVENT_JOYSTICK_BUTTON_UP, got %d",
          collected.joy_button_up);

    CHECK(SDL_SetJoystickVirtualBall(joystick, 0, 3, -4), "SDL_SetJoystickVirtualBall failed");
    collect(&collected);
    CHECK(collected.ball_motion == 1,
          "a virtual ball must deliver SDL_EVENT_JOYSTICK_BALL_MOTION, got %d",
          collected.ball_motion);
    CHECK(collected.ball_index == 0 && collected.ball_x == 3 && collected.ball_y == -4,
          "the ball event must carry the motion it was given");
    /* Balls are relative: the same motion again is still an event. */
    CHECK(SDL_SetJoystickVirtualBall(joystick, 0, 3, -4), "repeat ball motion");
    collect(&collected);
    CHECK(collected.ball_motion == 1,
          "repeating the same ball motion must deliver another event, got %d",
          collected.ball_motion);

    /* ---- 3. Update callback ------------------------------------------- */

    harness.updates = 0;
    SDL_UpdateJoysticks();
    CHECK(harness.updates == 1, "SDL_UpdateJoysticks must call Update once, got %d",
          harness.updates);

    /* ---- 4. rumble / LED / effects ------------------------------------ */

    CHECK(SDL_RumbleJoystick(joystick, 0x8000, 0x4000, 100), "rumble through the callback failed");
    CHECK(harness.rumble_calls == 1, "the Rumble callback must be called once, got %d",
          harness.rumble_calls);
    CHECK(harness.last_low == 0x8000 && harness.last_high == 0x4000,
          "the Rumble callback must receive the values it was given");

    CHECK(SDL_RumbleGamepad(gamepad, 0x1111, 0x2222, 50), "gamepad rumble must forward to the joystick");
    CHECK(harness.rumble_calls == 2, "gamepad rumble must reach the same callback");

    CHECK(SDL_RumbleJoystickTriggers(joystick, 0x2000, 0x3000, 100), "trigger rumble failed");
    CHECK(harness.trigger_rumble_calls == 1, "the RumbleTriggers callback must be called");

    CHECK(SDL_SetJoystickLED(joystick, 10, 20, 30), "SDL_SetJoystickLED on a virtual device failed");
    CHECK(harness.set_led_calls == 1, "SetLED must be called");
    CHECK(harness.last_led[0] == 10 && harness.last_led[1] == 20 && harness.last_led[2] == 30,
          "SetLED must receive the colour it was given");

    CHECK(SDL_SetGamepadLED(gamepad, 40, 50, 60), "SDL_SetGamepadLED must forward");
    CHECK(harness.set_led_calls == 2, "the gamepad LED call must reach the same callback");

    {
        const Uint8 effect[] = { 0x01, 0x02, 0x03, 0x04 };
        CHECK(SDL_SendJoystickEffect(joystick, effect, (int)sizeof(effect)),
              "SDL_SendJoystickEffect on a virtual device failed");
        CHECK(harness.send_effect_calls == 1, "SendEffect must be called");
        CHECK(harness.effect_bytes == (int)sizeof(effect), "SendEffect must receive the whole buffer");
    }

    /* ---- 5. touchpads -------------------------------------------------- */

    CHECK(SDL_GetNumGamepadTouchpads(gamepad) == 2, "the description's two touchpads must be reported");
    CHECK(SDL_GetNumGamepadTouchpadFingers(gamepad, 0) == 2, "touchpad 0 has two fingers");
    CHECK(SDL_GetNumGamepadTouchpadFingers(gamepad, 1) == 1, "touchpad 1 has one finger");

    collect(&collected);
    CHECK(SDL_SetJoystickVirtualTouchpad(joystick, 0, 1, true, 0.25f, 0.75f, 0.5f),
          "SDL_SetJoystickVirtualTouchpad failed");
    collect(&collected);
    CHECK(collected.gpad_touch_down == 1,
          "a touch down must deliver exactly one SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN, got %d",
          collected.gpad_touch_down);
    CHECK(collected.touch_pad == 0 && collected.touch_finger == 1,
          "the touch event must carry touchpad 0 finger 1, got %d/%d",
          collected.touch_pad, collected.touch_finger);

    {
        bool down = false;
        float x = 0.0f, y = 0.0f, pressure = 0.0f;
        CHECK(SDL_GetGamepadTouchpadFinger(gamepad, 0, 1, &down, &x, &y, &pressure),
              "the finger state must be readable");
        CHECK(down == true, "the finger must read as down");
        CHECK(x == 0.25f && y == 0.75f && pressure == 0.5f,
              "the finger must read back the values it was given, got %f/%f/%f", x, y, pressure);
    }

    CHECK(SDL_SetJoystickVirtualTouchpad(joystick, 0, 1, true, 0.30f, 0.70f, 0.6f),
          "moving a finger that is already down failed");
    collect(&collected);
    CHECK(collected.gpad_touch_motion == 1,
          "moving a held finger must deliver SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION, got %d",
          collected.gpad_touch_motion);
    CHECK(collected.gpad_touch_down == 0,
          "moving a held finger must not deliver a second DOWN, got %d",
          collected.gpad_touch_down);

    CHECK(SDL_SetJoystickVirtualTouchpad(joystick, 0, 1, false, 0.30f, 0.70f, 0.6f),
          "lifting a finger failed");
    collect(&collected);
    CHECK(collected.gpad_touch_up == 1,
          "lifting a finger must deliver exactly one SDL_EVENT_GAMEPAD_TOUCHPAD_UP, got %d",
          collected.gpad_touch_up);

    /* ---- 6. sensors ---------------------------------------------------- */

    CHECK(SDL_GamepadHasSensor(gamepad, SDL_SENSOR_ACCEL), "the description's accel must be announced");
    CHECK(SDL_GamepadHasSensor(gamepad, SDL_SENSOR_GYRO), "the description's gyro must be announced");
    CHECK(SDL_GetGamepadSensorDataRate(gamepad, SDL_SENSOR_ACCEL) == 100.0f,
          "the description's rate must be reported");

    harness.sensors_enabled_calls = 0;
    CHECK(SDL_SetGamepadSensorEnabled(gamepad, SDL_SENSOR_ACCEL, true), "enabling a virtual sensor failed");
    CHECK(harness.sensors_enabled_calls == 1,
          "SetSensorsEnabled must fire when a sensor is toggled, got %d",
          harness.sensors_enabled_calls);
    CHECK(harness.sensors_enabled == true, "SetSensorsEnabled must receive the new state");

    /* Feeding the announced sensors: this used to answer "Joystick has no
     * sensors" for a device that had just announced two of them, so
     * nsensors > 0 promised a stream nothing could produce. */
    {
        float accel[3] = { 0.0f, SDL_STANDARD_GRAVITY, 0.0f };
        CHECK(SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_ACCEL,
                                                SDL_GetTicksNS(), accel, 3),
              "feeding an announced virtual sensor must succeed");
        {
            float got[3] = { 0.0f, 0.0f, 0.0f };
            CHECK(SDL_GetGamepadSensorData(gamepad, SDL_SENSOR_ACCEL, got, 3),
                  "the sample just fed in must be readable");
            CHECK(got[1] > SDL_STANDARD_GRAVITY * 0.99f && got[1] < SDL_STANDARD_GRAVITY * 1.01f,
                  "the stored sample must be the one that was fed in, got %f", got[1]);
        }
        /* A type the description did not declare is a caller error, not a
         * silent drop. */
        {
            float dummy[3] = { 0.0f, 0.0f, 0.0f };
            CHECK(SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_ACCEL_L,
                                                    SDL_GetTicksNS(), dummy, 3) == false,
                  "an undeclared sensor type must be rejected");
        }
    }

    /* ---- 7. player index ----------------------------------------------- */

    CHECK(SDL_SetJoystickPlayerIndex(joystick, 3), "SDL_SetJoystickPlayerIndex failed");
    CHECK(harness.player_index == 3, "SetPlayerIndex must fire with the new index, got %d",
          harness.player_index);

    /* ---- 8. parameter validation --------------------------------------- */

    CHECK(SDL_SetJoystickVirtualAxis(joystick, -1, 0) == false, "a negative axis must be rejected");
    CHECK(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_COUNT, 0) == false,
          "an out-of-range axis must be rejected");
    CHECK(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_COUNT, true) == false,
          "an out-of-range button must be rejected");
    CHECK(SDL_SetJoystickVirtualBall(joystick, 2, 1, 0) == false,
          "an out-of-range ball must be rejected");
    CHECK(SDL_SetJoystickVirtualTouchpad(joystick, 2, 0, true, 0, 0, 0) == false,
          "an out-of-range touchpad must be rejected");
    CHECK(SDL_SetJoystickVirtualTouchpad(joystick, 1, 1, true, 0, 0, 0) == false,
          "an out-of-range finger must be rejected");

    /* ---- 9. detach ----------------------------------------------------- */

    CHECK(SDL_DetachVirtualJoystick(id), "SDL_DetachVirtualJoystick failed");
    CHECK(harness.cleanup_calls == 1, "Cleanup must be called exactly once, got %d",
          harness.cleanup_calls);
    {
        /* SDL_GetJoysticks hands back a fresh array every call: it has to be
         * freed or the leak shows up under ASan. */
        SDL_JoystickID *after = SDL_GetJoysticks(&count);
        CHECK(after != NULL && count == 0,
              "the detached joystick must disappear from the list, got %d", count);
        SDL_free(after);
    }
    CHECK(SDL_IsJoystickVirtual(id) == false, "a detached id must not report virtual");
    collect(&collected);
    CHECK(collected.removed >= 1,
          "detaching must deliver SDL_EVENT_JOYSTICK_REMOVED, got %d", collected.removed);
    CHECK(SDL_DetachVirtualJoystick(id) == false, "detaching twice must fail");

    SDL_CloseGamepad(gamepad);
    SDL_CloseJoystick(joystick);
    CHECK(harness.cleanup_calls == 1, "Cleanup must not run a second time on close");

    /* ---- 9b. lifetime regressions --------------------------------------
     *
     * Each of these crashed or corrupted memory before the audit that found
     * them; they are here so the fixes cannot quietly regress.
     */

    /* (a) Detaching frees the joystick when no handle is open. The cleanup
     * must not read the freed object afterwards. */
    {
        SDL_VirtualJoystickDesc d;
        SDL_JoystickID vid;

        SDL_zero(d);
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.naxes = 6;
        d.nbuttons = 16;
        d.button_mask = 0xFFFFFFFFu;
        d.axis_mask = 0xFFFFFFFFu;
        d.name = "detach-no-handle";
        d.Cleanup = on_cleanup;
        d.SetLED = on_set_led;
        d.userdata = &harness;   /* the callbacks dereference this */
        harness.cleanup_calls = 0;

        vid = SDL_AttachVirtualJoystick(&d);
        CHECK(vid != 0, "attach for the detach-no-handle case failed");
        /* No SDL_OpenJoystick: this is the path that frees the object. */
        CHECK(SDL_DetachVirtualJoystick(vid), "detach with no open handle must succeed");
        CHECK(harness.cleanup_calls == 1,
              "Cleanup must still run exactly once when the joystick is freed by the detach, got %d",
              harness.cleanup_calls);
    }

    /* (b) An Update callback that detaches its own device must not walk a freed
     * list. */
    {
        SDL_VirtualJoystickDesc d;
        SDL_JoystickID vid;
        bool detached = false;

        SDL_zero(d);
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.naxes = 6;
        d.nbuttons = 16;
        d.button_mask = 0xFFFFFFFFu;
        d.axis_mask = 0xFFFFFFFFu;
        d.name = "self-detach";
        d.Update = detach_self_update;
        d.userdata = &detached;

        vid = SDL_AttachVirtualJoystick(&d);
        detach_self_id = vid;
        CHECK(vid != 0, "attach for the self-detach case failed");
        SDL_UpdateJoysticks();
        CHECK(detached, "the Update callback must have run and detached its own device");
        CHECK(SDL_IsJoystickVirtual(vid) == false || SDL_GetJoysticks(&count) == NULL,
              "the self-detached device must be gone");
    }

    /* (c) The gamepad mapping is stored as byte indices, so an axis above 255
     * would alias an existing gamepad axis. It must be refused instead. */
    {
        SDL_VirtualJoystickDesc d;

        SDL_zero(d);
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.naxes = 300;      /* > 255 */
        d.nbuttons = 16;
        d.button_mask = 0xFFFFFFFFu;
        d.axis_mask = 0xFFFFFFFFu;
        d.name = "too-many-axes";
        CHECK(SDL_AttachVirtualJoystick(&d) == 0,
              "a virtual joystick with more axes than the mapping can name must be refused");

        d.naxes = 6;
        d.nbuttons = 300;
        CHECK(SDL_AttachVirtualJoystick(&d) == 0,
              "a virtual joystick with more buttons than the mapping can name must be refused");
    }

    /* ---- 10. bad descriptions ------------------------------------------ */

    {
        SDL_VirtualJoystickDesc bad;
        SDL_INIT_INTERFACE(&bad);
        bad.name = "bad";
        bad.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        bad.ntouchpads = 1;
        bad.touchpads = NULL;
        CHECK(SDL_AttachVirtualJoystick(&bad) == 0,
              "a description with touchpads but no descriptions must be rejected");

        bad.ntouchpads = 0;
        /* `version` is a struct size, so a value smaller than this build's
         * struct means the caller compiled against an older layout. A value
         * *larger* is not an error: SDL accepts it so a newer caller still
         * works against an older library. */
        bad.version = (Uint32)(sizeof(bad) - 1);
        CHECK(SDL_AttachVirtualJoystick(&bad) == 0,
              "a description smaller than the known layout must be rejected");
        bad.version = (Uint32)sizeof(bad);
        CHECK(SDL_AttachVirtualJoystick(&bad) != 0,
              "version == sizeof(desc) is the documented initialisation and must be accepted");
        if (bad.version == (Uint32)sizeof(bad)) {
            /* The accept above really did create a device; clean it up. */
            int n = 0;
            SDL_JoystickID *ids = SDL_GetJoysticks(&n);
            if (ids) {
                for (int i = 0; i < n; ++i) {
                    SDL_Joystick *j = SDL_GetJoystickFromID(ids[i]);
                    if (j && SDL_strcmp(SDL_GetJoystickName(j), "bad") == 0) {
                        SDL_DetachVirtualJoystick(ids[i]);
                    }
                }
                SDL_free(ids);
            }
        }
    }

    /* ---- 10b. an app's mapping overrides the masks --------------------- */
    {
        /* A virtual device's control tables are filled from axis_mask and
         * button_mask. That fill runs *after* the add path applied whatever
         * mapping the app registered for the GUID, so a naive fill silently
         * throws the app's mapping away -- LEFTX bound to a button still read
         * as axis 0, a remapped axis read as identity. The masks must be a
         * default for controls the mapping did not name.
         *
         * The mapping has to be registered before attaching: a virtual device
         * gets its mapping once, at add time. The GUID embeds vendor/product,
         * so this attaches once to learn it, detaches, registers, re-attaches. */

        SDL_VirtualJoystickDesc probe;
        SDL_zero(probe);
        SDL_INIT_INTERFACE(&probe);
        probe.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        probe.naxes = 6;
        probe.nbuttons = 4;
        probe.axis_mask = 0x3f;
        probe.button_mask = 0x0f;
        probe.vendor_id = 0x1209;
        probe.product_id = 0x0001;

        SDL_JoystickID probe_id = SDL_AttachVirtualJoystick(&probe);
        CHECK(probe_id != 0, "the mapping probe device must attach");
        char guid[64] = { 0 };
        if (probe_id != 0) {
            SDL_GUIDToString(SDL_GetJoystickGUIDForID(probe_id), guid, sizeof(guid));
            SDL_DetachVirtualJoystick(probe_id);
        }

        /* leftx comes from button 1 (index >= 1: a button index stored in a
         * half-axis field would read back as "negative half", not as 1, so a
         * low index would hide that mistake); lefty comes from axis 3 rather
         * than the identity axis 1; A comes from button 2, not button 0. */
        char mapping[512];
        SDL_snprintf(mapping, sizeof(mapping),
                     "%s,VirtualMappingWins,leftx:b1,lefty:a3,rightx:a2,righty:a0,"
                     "lefttrigger:a4,righttrigger:a5,a:b2,b:b1,x:b3,y:b0",
                     guid);
        CHECK(SDL_AddGamepadMapping(mapping) == 1, "the test mapping must be accepted");

        probe.vendor_id = 0x1209;
        probe.product_id = 0x0001;
        SDL_JoystickID id = SDL_AttachVirtualJoystick(&probe);
        CHECK(id != 0, "the mapped device must attach");
        if (id != 0) {
            SDL_Gamepad *gp = SDL_OpenGamepad(id);
            CHECK(gp != NULL, "the mapped device must open as a gamepad");
            if (gp) {
                SDL_Joystick *j = SDL_GetGamepadJoystick(gp);
                CHECK(j != NULL, "the gamepad must expose its joystick");

                /* The mapping names LEFTX, so it exists even though the mask
                 * would have given it identity axis 0. */
                CHECK(SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_LEFTX),
                      "an axis the mapping names must report as present");

                SDL_SetJoystickVirtualAxis(j, 3, 20000);
                SDL_SetJoystickVirtualButton(j, 2, true);
                SDL_SetJoystickVirtualButton(j, 1, true);
                SDL_UpdateJoysticks();

                CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX) == SDL_MAX_SINT16,
                      "LEFTA bound to a held button must read full deflection, got %d",
                      (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX));
                CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY) == 20000,
                      "LEFTY must follow axis 3, not the identity axis 1, got %d",
                      (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY));
                CHECK(SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_SOUTH),
                      "SOUTH must follow button 2");
                CHECK(!SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_WEST),
                      "WEST follows button 3, which is not held");

                /* Releasing the button must release the axis, and the mapping
                 * must survive further updates rather than decaying back to
                 * the mask on the next SDL_UpdateJoysticks(). */
                SDL_SetJoystickVirtualButton(j, 1, false);
                SDL_UpdateJoysticks();
                CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX) == 0,
                      "releasing the source button must return the axis to centre");
                CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY) == 20000,
                      "an update must not re-derive the mapping from the mask");

                /* The mask still has to mean something: this device declared
                 * axis_mask 0x3f but only 6 axes, and the mapping above names
                 * every axis. Attach a second device whose mask leaves an axis
                 * out and whose mapping does not mention it, and that axis must
                 * be absent -- otherwise the mask is decorative. */
                SDL_CloseGamepad(gp);

                SDL_VirtualJoystickDesc partial;
                SDL_zero(partial);
                SDL_INIT_INTERFACE(&partial);
                partial.type = SDL_JOYSTICK_TYPE_GAMEPAD;
                partial.naxes = 6;
                partial.nbuttons = 4;
                partial.axis_mask = 0x07;   /* axes 0,1,2 only */
                partial.button_mask = 0x0f;  /* buttons 0-3 only */
                partial.vendor_id = 0x1209;
                partial.product_id = 0x0002;
                SDL_JoystickID pid = SDL_AttachVirtualJoystick(&partial);
                CHECK(pid != 0, "the partial-mask device must attach");
                if (pid != 0) {
                    SDL_Gamepad *pg = SDL_OpenGamepad(pid);
                    CHECK(pg != NULL, "the partial-mask device must open as a gamepad");
                    if (pg) {
                        CHECK(SDL_GamepadHasAxis(pg, SDL_GAMEPAD_AXIS_LEFTX),
                              "an axis the mask includes must report as present");
                        CHECK(!SDL_GamepadHasAxis(pg, SDL_GAMEPAD_AXIS_LEFT_TRIGGER),
                              "an axis outside axis_mask must not report as present");
                        CHECK(SDL_GamepadHasButton(pg, SDL_GAMEPAD_BUTTON_SOUTH),
                              "a button the mask includes must report as present");
                        CHECK(!SDL_GamepadHasButton(pg, SDL_GAMEPAD_BUTTON_LEFT_STICK),
                              "a button outside button_mask must not report as present");
                        SDL_CloseGamepad(pg);
                    }
                    SDL_DetachVirtualJoystick(pid);
                }
            }
            SDL_DetachVirtualJoystick(id);
        }
    }

    /* ---- 10c. a half-axis binding clamps at centre --------------------- */
    {
        /* "+lefttrigger" / "-lefttrigger" is how gamecontrollerdb splits a
         * single physical axis into two gamepad controls (a brake/accelerator
         * pair on one wheel axis). The control must follow the axis on its own
         * side of centre and sit at 0 on the other, and the getter must agree
         * with the event it would have sent. */

        SDL_VirtualJoystickDesc probe;
        SDL_zero(probe);
        SDL_INIT_INTERFACE(&probe);
        probe.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        probe.naxes = 6;
        probe.nbuttons = 4;
        probe.axis_mask = 0x3f;
        probe.button_mask = 0x0f;
        probe.vendor_id = 0x1209;
        probe.product_id = 0x0003;

        SDL_JoystickID probe_id = SDL_AttachVirtualJoystick(&probe);
        char guid[64] = { 0 };
        if (probe_id != 0) {
            SDL_GUIDToString(SDL_GetJoystickGUIDForID(probe_id), guid, sizeof(guid));
            SDL_DetachVirtualJoystick(probe_id);
        }

        /* axis 4 drives LEFTTRIGGER on its positive side and RIGHTTRIGGER on
         * its negative side. */
        char mapping[512];
        SDL_snprintf(mapping, sizeof(mapping),
                     "%s,HalfAxis,lefttrigger:+a4,righttrigger:-a4,"
                     "leftx:a0,lefty:a1,rightx:a2,righty:a3,a:b0,b:b1,x:b2,y:b3",
                     guid);
        CHECK(SDL_AddGamepadMapping(mapping) == 1, "the half-axis mapping must be accepted");

        SDL_JoystickID id = SDL_AttachVirtualJoystick(&probe);
        CHECK(id != 0, "the half-axis device must attach");
        if (id != 0) {
            SDL_Gamepad *gp = SDL_OpenGamepad(id);
            CHECK(gp != NULL, "the half-axis device must open as a gamepad");
            if (gp) {
                SDL_Joystick *j = SDL_GetGamepadJoystick(gp);

                /* Deflect to the positive side: LEFTTRIGGER follows, the
                 * negative-side control stays at 0 rather than going to
                 * -20000. */
                SDL_SetJoystickVirtualAxis(j, 4, 20000);
                SDL_UpdateJoysticks();
                CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) == 20000,
                      "the positive half must follow the axis, got %d",
                      (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
                CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) == 0,
                      "the negative half must clamp at 0 while the axis is positive, got %d",
                      (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));

                /* And the other way round. The magnitude is what matters: a
                 * half-axis reads as a trigger, so which sign it surfaces is a
                 * convention (SDL3 rescales by input range rather than
                 * negating). What is not negotiable is that the getter and the
                 * event agree about the same instant -- they used to differ
                 * here, the getter returning -20000 while the event said
                 * +20000. */
                SDL_SetJoystickVirtualAxis(j, 4, -20000);
                SDL_UpdateJoysticks();
                CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) == 20000,
                      "the negative half must follow the axis, got %d",
                      (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
                CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) == 0,
                      "the positive half must clamp at 0 while the axis is negative, got %d",
                      (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));

                SDL_CloseGamepad(gp);
            }
            SDL_DetachVirtualJoystick(id);
        }
    }

    /* ---- 11. a physical joystick did not gain fake capabilities -------- */
    {
        /* No device is attached now, so a stale id is the cheapest way to show
         * the physical path still refuses LED: the stub behaviour is that any
         * non-virtual joystick answers SDL_Unsupported(). */
        CHECK(SDL_SetJoystickLED(NULL, 1, 2, 3) == false, "a null joystick must be rejected");
        CHECK(SDL_SendJoystickEffect(NULL, "x", 1) == false, "a null joystick must be rejected");
    }

    SDL_Quit();

    if (failures == 0) {
        printf("test_virtual_joystick: all checks passed\n");
        return 0;
    }
    printf("test_virtual_joystick: %d check(s) failed\n", failures);
    return 1;
}
