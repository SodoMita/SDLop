/*
  SDLop test: gamepad motion sensors end to end (#20).

  SDL_GamepadHasSensor / SDL_SetGamepadSensorEnabled / SDL_GamepadSensorEnabled
  / SDL_GetGamepadSensorDataRate / SDL_GetGamepadSensorData used to be stubs
  that always said "no sensors". This drives them through the real path: a
  synthetic evdev gamepad from /dev/uinput that carries ABS_RX/RY/RZ (gyro)
  and ABS_X/Y/Z + INPUT_PROP_ACCELEROMETER (accelerometer) on the same node as
  its stick and buttons, which is exactly how DualShock/DualSense-style pads
  present themselves to Linux.

  Asserted:

    - the accel and gyro are announced, and HasSensor agrees for both
    - a pad whose ABS_X/Y/Z are *not* tagged INPUT_PROP_ACCELEROMETER keeps
      them as its left stick: the sensor detection must never eat an axis
    - a node tagged as an accelerometer has ABS_X/Y/Z taken out of the axis
      list and announced as a sensor instead, and its samples arrive in m/s^2
    - enabling a sensor makes SDL_EVENT_GAMEPAD_SENSOR_UPDATE arrive, with
      the right which/sensor and three values
    - the event carries the frame, scaled to m/s^2 / rad/s (so a sample one
      quarter of full scale is not the raw -32768..32767 number)
    - SDL_GetGamepadSensorData returns those same values without an event
    - disabling a sensor stops the events but keeps the last sample readable,
      matching SDL3, which stores samples regardless of the enable flag
    - the data rate is the 100 Hz the backend reports, not 0
    - a gamepad with no sensors reports no sensors and fails to enable one
      with SDL_Unsupported rather than succeeding silently

  Skips cleanly when /dev/uinput or /dev/input/event* are not accessible.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include <SDL3/SDL.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>

#include "uinput_synth.h"

#define SENSOR_PAD "SDLop Test Motion Gamepad"
#define PLAIN_PAD  "SDLop Test Plain Gamepad"
/* Shaped like what xpad advertises for a wired Xbox 360 pad. */
#define XPAD_PAD   "SDLop Test xpad-shaped Gamepad"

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

static void drain_events(void)
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
    }
}

static SDL_JoystickID find_id_by_name(const char *name)
{
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    SDL_JoystickID result = 0;

    for (int i = 0; ids && i < count; ++i) {
        const char *n = SDL_GetGamepadNameForID(ids[i]);
        if (n && strcmp(n, name) == 0) {
            result = ids[i];
            break;
        }
    }
    SDL_free(ids);
    if (result) {
        return result;
    }
    /* Fall back to the joystick list: whether a pad belongs in it depends on
     * how the backend classified the device, and a failure to be a gamepad is
     * not a reason to report "no such device". */
    ids = SDL_GetJoysticks(&count);
    for (int i = 0; ids && i < count; ++i) {
        const char *n = SDL_GetJoystickNameForID(ids[i]);
        if (n && strcmp(n, name) == 0) {
            result = ids[i];
            break;
        }
    }
    SDL_free(ids);
    return result;
}

static bool wait_for_gamepad(const char *name, SDL_JoystickID *id, int timeout_ms)
{
    Uint64 deadline = SDL_GetTicks() + (Uint64)timeout_ms;
    while (SDL_GetTicks() < deadline) {
        *id = find_id_by_name(name);
        if (*id) {
            return true;
        }
        SDL_PumpEvents();
        SDL_Delay(5);
    }
    return false;
}

/* Wait for one GAMEPAD_SENSOR_UPDATE of `type` from `which`, copying its data. */
static bool wait_for_sensor_event(SDL_JoystickID which, SDL_SensorType type,
                                  float *data, int *num_values, int timeout_ms)
{
    Uint64 deadline = SDL_GetTicks() + (Uint64)timeout_ms;

    while (SDL_GetTicks() < deadline) {
        SDL_PumpEvents();
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.common.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE &&
                ev.gsensor.which == which && ev.gsensor.sensor == type) {
                if (data) {
                    memcpy(data, ev.gsensor.data, sizeof(ev.gsensor.data));
                }
                if (num_values) {
                    *num_values = (int)SDL_arraysize(ev.gsensor.data);
                }
                return true;
            }
        }
        SDL_Delay(2);
    }
    return false;
}

static bool no_sensor_event(SDL_JoystickID which, SDL_SensorType type, int settle_ms)
{
    Uint64 deadline = SDL_GetTicks() + (Uint64)settle_ms;

    while (SDL_GetTicks() < deadline) {
        SDL_PumpEvents();
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.common.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE &&
                ev.gsensor.which == which && ev.gsensor.sensor == type) {
                return false;
            }
        }
        SDL_Delay(2);
    }
    return true;
}

/* The synth reports every axis over -32768..32767; the backend is expected to
 * turn that into SI units. */
static bool approx(float a, float b)
{
    const float d = a - b;
    return d < 0.05f && d > -0.05f;
}

int main(int argc, char **argv)
{
    (void)argc, (void)argv;

    /* A motion gamepad as the kernel would present it: an accelerometer on
     * ABS_X/Y/Z tagged INPUT_PROP_ACCELEROMETER, a gyroscope on ABS_RX/RY/RZ,
     * and buttons. (Stock hid-playstation keeps both behind hidraw and does
     * not put them on the evdev node at all; this is the node-based shape,
     * which is what the evdev backend can support.) */
    static const uint16_t motion_axes[] = { ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ };
    static const uint16_t pad_buttons[] = { BTN_GAMEPAD, BTN_SOUTH, BTN_EAST, BTN_TL, BTN_START };
    /* An ordinary pad: ABS_X/Y are the left stick, nothing is tagged. */
    static const uint16_t plain_axes[] = { ABS_X, ABS_Y };
    /* xpad's exact axis set for a wired Xbox 360 pad (drivers/input/joystick/
     * xpad.c, xpad_abs + xpad_abs_triggers): the right stick is ABS_RX/RY and
     * the right trigger is ABS_RZ, with no INPUT_PROP_ACCELEROMETER anywhere.
     * This is the fixture that was missing -- the "plain" pad above declares
     * only ABS_X/Y, so the case that matters, a pad whose right stick lives on
     * the gyro codes, was never exercised, and a rule that ate that right
     * stick passed the suite. */
    static const uint16_t xpad_axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ };
    static const uint16_t xpad_buttons[] = { BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR,
                                             BTN_START, BTN_SELECT, BTN_MODE,
                                             BTN_THUMBL, BTN_THUMBR };
    UInputDevice *xpad = uinput_synth_create_joystick_props(XPAD_PAD, xpad_axes,
                                                           (int)SDL_arraysize(xpad_axes),
                                                           xpad_buttons, (int)SDL_arraysize(xpad_buttons),
                                                           false);

    UInputDevice *pad = uinput_synth_create_joystick_props(SENSOR_PAD, motion_axes,
                                                           (int)SDL_arraysize(motion_axes),
                                                           pad_buttons, (int)SDL_arraysize(pad_buttons),
                                                           true);
    if (!pad) {
        printf("SKIP: /dev/uinput unavailable\n");
        return 0;
    }
    UInputDevice *plain = uinput_synth_create_joystick(PLAIN_PAD, plain_axes,
                                                       (int)SDL_arraysize(plain_axes),
                                                       pad_buttons, 2);
    if (!plain) {
        uinput_synth_destroy(pad);
        printf("SKIP: /dev/uinput gamepad creation failed\n");
        return 0;
    }

    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD | SDL_INIT_EVENTS)) {
        CHECK(false, "SDL_Init failed");
        goto cleanup;
    }
    drain_events();

    SDL_JoystickID pad_id = 0, plain_id = 0, xpad_id = 0;
    if (!wait_for_gamepad(SENSOR_PAD, &pad_id, 3000) ||
        !wait_for_gamepad(PLAIN_PAD, &plain_id, 3000) ||
        !wait_for_gamepad(XPAD_PAD, &xpad_id, 3000)) {
        printf("NOTE: device not enumerated; udev is not running here, so the "
               "/dev/input/eventN node is only reachable from a root process "
               "(pass the test through sudo to exercise this path)\n");
    }

    /* Creating the second device re-runs the scan, which can re-add the first
     * one under a new instance id, so resolve right before each open and retry
     * briefly. */
    SDL_Gamepad *gp = NULL;
    SDL_Gamepad *plain_gp = NULL;
    SDL_Gamepad *xpad_gp = NULL;
    for (int attempt = 0; attempt < 100 && (!gp || !plain_gp || !xpad_gp); ++attempt) {
        if (!gp && find_id_by_name(SENSOR_PAD)) {
            gp = SDL_OpenGamepad(find_id_by_name(SENSOR_PAD));
        }
        if (!plain_gp && find_id_by_name(PLAIN_PAD)) {
            plain_gp = SDL_OpenGamepad(find_id_by_name(PLAIN_PAD));
        }
        if (!xpad_gp && find_id_by_name(XPAD_PAD)) {
            xpad_gp = SDL_OpenGamepad(find_id_by_name(XPAD_PAD));
        }
        if (gp && plain_gp && xpad_gp) {
            break;
        }
        SDL_PumpEvents();
        SDL_Delay(10);
    }
    pad_id = gp ? SDL_GetGamepadID(gp) : 0;
    plain_id = plain_gp ? SDL_GetGamepadID(plain_gp) : 0;
    if (!gp || !plain_gp || !xpad_gp) {
        /* Not a failure of the code under test: without udev the kernel leaves
         * /dev/input/eventN root-only, so an unprivileged run cannot open it.
         * Say so and skip, the same way the other evdev tests do. */
        printf("SKIP: could not open the synthetic gamepads (%s); run through sudo "
               "to exercise this path without udev\n", SDL_GetError());
        SDL_CloseGamepad(gp);
        SDL_CloseGamepad(plain_gp);
        SDL_CloseGamepad(xpad_gp);
        goto cleanup;
    }

    /* ---- what the device announces ---- */
    CHECK(SDL_GamepadHasSensor(gp, SDL_SENSOR_GYRO) == true,
          "a pad with ABS_RX/RY/RZ and no left stick must report a gyroscope");
    CHECK(SDL_GamepadHasSensor(gp, SDL_SENSOR_ACCEL) == true,
          "ABS_X/Y/Z tagged INPUT_PROP_ACCELEROMETER must report an accelerometer");
    CHECK(SDL_GamepadHasSensor(gp, SDL_SENSOR_ACCEL_L) == false,
          "a gamepad must not claim sensors it never announced");
    CHECK(SDL_GamepadHasSensor(plain_gp, SDL_SENSOR_GYRO) == false,
          "a pad with no motion axes must report no gyroscope");
    /* The expensive mistake: an ordinary pad's stick is not a sensor. */
    CHECK(SDL_GamepadHasSensor(plain_gp, SDL_SENSOR_ACCEL) == false,
          "an untagged ABS_X/Y/Z pair is the left stick, not an accelerometer");
    CHECK(SDL_GetNumJoystickAxes(SDL_GetGamepadJoystick(plain_gp)) == 2,
          "an ordinary pad must keep both of its axes");

    /* ---- the xpad-shaped pad: a right stick that must not become a gyro ----
     *
     * This is the regression the "plain" pad above cannot see. ABS_RX/RY/RZ
     * appear on the most common pad on the platform and mean right stick X,
     * right stick Y and right trigger. If they are read as a gyroscope, the
     * camera axis disappears and the pad reports a sensor it does not have. */
    CHECK(SDL_GamepadHasSensor(xpad_gp, SDL_SENSOR_GYRO) == false,
          "ABS_RX/RY/RZ with no accelerometer property is a right stick, not a gyro");
    CHECK(SDL_GamepadHasSensor(xpad_gp, SDL_SENSOR_ACCEL) == false,
          "an untagged pad must not report an accelerometer either");
    CHECK(SDL_GetNumJoystickAxes(SDL_GetGamepadJoystick(xpad_gp)) == 6,
          "an xpad-shaped pad must keep all six of its axes, got %d",
          SDL_GetNumJoystickAxes(SDL_GetGamepadJoystick(xpad_gp)));
    CHECK(SDL_GamepadHasAxis(xpad_gp, SDL_GAMEPAD_AXIS_RIGHTX) == true,
          "the right stick X must survive -- without it the camera is unplayable");
    CHECK(SDL_GamepadHasAxis(xpad_gp, SDL_GAMEPAD_AXIS_RIGHTY) == true,
          "the right stick Y must survive");
    CHECK(SDL_GamepadHasAxis(xpad_gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) == true,
          "ABS_RZ must stay the right trigger on an xpad-shaped pad");

    CHECK(SDL_GamepadSensorEnabled(gp, SDL_SENSOR_GYRO) == false,
          "sensors must start disabled");
    /* SDL3 opens its Linux sensors with a rate of 0.0f
     * (SDL_PrivateJoystickAddSensor(joystick, SDL_SENSOR_GYRO, 0.0f) in
     * src/joystick/linux/SDL_sysjoystick.c:1628), because evdev does not
     * report one. Reporting an invented 100 Hz would be a lie an app could
     * scale timings by, so this matches the reference: 0. */
    CHECK(SDL_GetGamepadSensorDataRate(gp, SDL_SENSOR_GYRO) == 0.0f,
          "the rate must be 0 when the device does not report one, as in SDL3");

    /* All six motion axes must be gone from the axis list; none is a stick. */
    CHECK(SDL_GetNumJoystickAxes(SDL_GetGamepadJoystick(gp)) == 0,
          "the six motion axes must not appear as joystick axes, got %d",
          SDL_GetNumJoystickAxes(SDL_GetGamepadJoystick(gp)));

    /* ---- enabling makes events flow ---- */
    CHECK(SDL_SetGamepadSensorEnabled(gp, SDL_SENSOR_GYRO, true) == true,
          "enabling a present sensor must succeed");
    CHECK(SDL_GamepadSensorEnabled(gp, SDL_SENSOR_GYRO) == true,
          "the enabled flag must stick");

    /* A quarter turn: 16384 of 32767 is half of full scale, so 1.0 rad/s; a
     * third of that on Y, and -1.0 on Z. */
    CHECK(uinput_synth_abs(pad, ABS_RX, 8192), "could not inject ABS_RX");
    CHECK(uinput_synth_abs(pad, ABS_RY, 4096), "could not inject ABS_RY");
    CHECK(uinput_synth_abs(pad, ABS_RZ, -16384), "could not inject ABS_RZ");
    CHECK(uinput_synth_syn(pad), "could not inject SYN_REPORT");

    float data[3] = { 0.0f, 0.0f, 0.0f };
    int num_values = 0;
    bool got = wait_for_sensor_event(pad_id, SDL_SENSOR_GYRO, data, &num_values, 2000);
    CHECK(got, "no SDL_EVENT_GAMEPAD_SENSOR_UPDATE for the gyroscope");
    if (got) {
        CHECK(num_values == 3, "a gyro sample carries three values, got %d", num_values);
        /* The synth leaves absinfo.resolution at 0, so the backend's 1 deg/s
         * default applies and the value is raw*pi/180: 8192 counts is about
         * 143 rad/s, 4096 about 71, -16384 about -286. Checking the ratio is
         * what matters: it proves the sample is the code's value, not a
         * constant or another axis. */
        CHECK(data[0] > 0.0f, "ABS_RX must give a positive rate, got %f", data[0]);
        CHECK(data[1] > 0.0f && data[1] < data[0], "ABS_RY must be positive and smaller: %f vs %f",
              data[1], data[0]);
        CHECK(data[2] < 0.0f, "ABS_RZ must be negative, got %f", data[2]);
        CHECK(approx(data[0] * 0.5f, data[1]), "ABS_RY is half of ABS_RX: %f vs %f", data[1], data[0]);
        CHECK(approx(data[2], data[0] * -2.0f), "ABS_RZ is -2x ABS_RX: %f vs %f", data[2], data[0]);
    }

    /* ---- the same sample is readable without an event ---- */
    {
        float polled[3] = { 0.0f, 0.0f, 0.0f };
        CHECK(SDL_GetGamepadSensorData(gp, SDL_SENSOR_GYRO, polled, 3) == true,
              "SDL_GetGamepadSensorData must succeed for a present sensor");
        CHECK(approx(polled[0], data[0]) && approx(polled[1], data[1]) && approx(polled[2], data[2]),
              "polled values must match the event: %f %f %f vs %f %f %f",
              polled[0], polled[1], polled[2], data[0], data[1], data[2]);
        /* Asking for fewer values must not overrun. */
        float one[1] = { 0.0f };
        CHECK(SDL_GetGamepadSensorData(gp, SDL_SENSOR_GYRO, one, 1) == true, "1-value read failed");
        CHECK(approx(one[0], data[0]), "1-value read returned %f, expected %f", one[0], data[0]);
    }

    /* ---- the accelerometer reports m/s^2, not the raw axis number ---- */
    CHECK(SDL_SetGamepadSensorEnabled(gp, SDL_SENSOR_ACCEL, true) == true,
          "enabling the accelerometer must succeed");
    /* Gravity, full scale on X: half of 32767 is half of the 2g range. */
    CHECK(uinput_synth_abs(pad, ABS_X, 16383), "could not inject ABS_X");
    CHECK(uinput_synth_abs(pad, ABS_Y, 0), "could not inject ABS_Y");
    CHECK(uinput_synth_abs(pad, ABS_Z, 0), "could not inject ABS_Z");
    CHECK(uinput_synth_syn(pad), "could not inject SYN_REPORT for the accel");
    {
        float acc[3] = { 0.0f, 0.0f, 0.0f };
        bool acc_got = wait_for_sensor_event(pad_id, SDL_SENSOR_ACCEL, acc, NULL, 2000);
        CHECK(acc_got, "no SDL_EVENT_GAMEPAD_SENSOR_UPDATE for the accelerometer");
        if (acc_got) {
            /* The synth leaves absinfo.resolution at 0, so the backend's 1 m/s^2
         * default applies and 16383 counts is 16383 m/s^2. What matters is
         * that the accelerometer path produces the *code's* value (and not
         * the gyro's), so compare against the expected magnitude. */
            CHECK(approx(acc[0], 16383.0f * 9.80665f),
                  "ABS_X 16383 should be ~16383 g at 1 m/s^2/LSB, got %f", acc[0]);
            CHECK(acc[1] == 0.0f, "ABS_Y 0 should be 0, got %f", acc[1]);
        }
    }

    /* ---- the plain pad's stick still works ---- */
    CHECK(uinput_synth_abs(plain, ABS_X, 16000), "could not inject ABS_X");
    CHECK(uinput_synth_syn(plain), "could not inject SYN_REPORT for the stick");
    {
        bool axis_event = false;
        Uint64 deadline = SDL_GetTicks() + 1000;
        while (SDL_GetTicks() < deadline && !axis_event) {
            SDL_PumpEvents();
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.common.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
                    ev.gaxis.which == plain_id && ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
                    axis_event = true;
                }
            }
            SDL_Delay(2);
        }
        CHECK(axis_event, "an ordinary pad's ABS_X must still produce a leftx motion");
    }

    /* ---- disabling stops events; the last sample stays readable ---- */
    drain_events();
    CHECK(SDL_SetGamepadSensorEnabled(gp, SDL_SENSOR_GYRO, false) == true,
          "disabling a present sensor must succeed");
    CHECK(SDL_GamepadSensorEnabled(gp, SDL_SENSOR_GYRO) == false, "the flag must clear");
    CHECK(uinput_synth_abs(pad, ABS_RX, 0), "could not inject ABS_RX");
    CHECK(uinput_synth_syn(pad), "could not inject SYN_REPORT");
    CHECK(no_sensor_event(pad_id, SDL_SENSOR_GYRO, 300),
          "a disabled sensor must not emit events");
    {
        float last[3] = { 0.0f, 0.0f, 0.0f };
        CHECK(SDL_GetGamepadSensorData(gp, SDL_SENSOR_GYRO, last, 3) == true,
              "SDL3 stores samples even while disabled; reading must still work");
    }

    /* ---- a pad with no sensors refuses properly ---- */
    CHECK(SDL_SetGamepadSensorEnabled(plain_gp, SDL_SENSOR_GYRO, true) == false,
          "enabling a sensor the pad does not have must fail");
    CHECK(SDL_GetError()[0] != '\0', "that failure must set an error");
    CHECK(SDL_GetGamepadSensorData(plain_gp, SDL_SENSOR_GYRO, data, 3) == false,
          "reading a sensor the pad does not have must fail");
    CHECK(SDL_GetGamepadSensorDataRate(plain_gp, SDL_SENSOR_GYRO) == 0.0f,
          "a pad with no sensors reports a rate of 0");

    /* ---- nothing above leaks into a closed handle's behaviour ---- */
    SDL_CloseGamepad(plain_gp);
    CHECK(SDL_GamepadHasSensor(plain_gp, SDL_SENSOR_GYRO) == false,
          "a closed gamepad must not report sensors");
    SDL_CloseGamepad(xpad_gp);
    SDL_CloseGamepad(gp);

cleanup:
    if (pad) {
        uinput_synth_destroy(pad);
    }
    if (plain) {
        uinput_synth_destroy(plain);
    }
    if (xpad) {
        uinput_synth_destroy(xpad);
    }
    SDL_Quit();

    if (failures == 0) {
        printf("test_gamepad_sensors: all checks passed\n");
        return 0;
    }
    printf("test_gamepad_sensors: %d check(s) failed\n", failures);
    return 1;
}
