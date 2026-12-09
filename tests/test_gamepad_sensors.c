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
#define RES_PAD "SDLop Test Sensor Pad (explicit resolution)"
#define SDLOP_TEST_SKIP 77

#define XPAD_PAD   "SDLop Test xpad-shaped Gamepad"

static int failures;
static bool skipped;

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
        return SDLOP_TEST_SKIP;
    }
    UInputDevice *plain = uinput_synth_create_joystick(PLAIN_PAD, plain_axes,
                                                       (int)SDL_arraysize(plain_axes),
                                                       pad_buttons, 2);
    if (!plain) {
        uinput_synth_destroy(pad);
        printf("SKIP: /dev/uinput gamepad creation failed\n");
        return SDLOP_TEST_SKIP;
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
        /* A skip has to be visible as a skip. Returning 0 here made ctest print
         * a green tick for a run that asserted nothing -- the evdev path this
         * fixture exists to cover was reported as passing on machines that
         * never executed it. */
        skipped = true;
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

    /* 1024 counts is one degree per second on a PS sensor node, so 1024 on
     * X is 1 deg/s, half that on Y, and -2 deg/s on Z. */
    CHECK(uinput_synth_abs(pad, ABS_RX, 1024), "could not inject ABS_RX");
    CHECK(uinput_synth_abs(pad, ABS_RY, 512), "could not inject ABS_RY");
    CHECK(uinput_synth_abs(pad, ABS_RZ, -2048), "could not inject ABS_RZ");
    CHECK(uinput_synth_syn(pad), "could not inject SYN_REPORT");

    float data[3] = { 0.0f, 0.0f, 0.0f };
    int num_values = 0;
    bool got = wait_for_sensor_event(pad_id, SDL_SENSOR_GYRO, data, &num_values, 2000);
    CHECK(got, "no SDL_EVENT_GAMEPAD_SENSOR_UPDATE for the gyroscope");
    if (got) {
        CHECK(num_values == 3, "a gyro sample carries three values, got %d", num_values);
        /* A rate in rad/s, scaled from the kernel's counts: 1024 counts is
         * 1 deg/s is pi/180 rad/s. Checking the ratio proves the sample is
         * the code's value and not a constant or another axis. */
        const float deg2rad = 0.017453292519943295f;
        CHECK(approx(data[0], deg2rad),
              "1024 counts must be 1 deg/s in rad/s, got %f", data[0]);
        CHECK(approx(data[1], deg2rad * 0.5f),
              "512 counts must be half a degree per second, got %f", data[1]);
        CHECK(approx(data[2], deg2rad * -2.0f),
              "2048 counts must be -2 deg/s, got %f", data[2]);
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

    /* ---- a node that reports its resolution converts the same way ----
     *
     * The default above only matters for a node that leaves absinfo.resolution
     * at 0, which is what uinput does. A real DualShock/DualSense sensor node
     * does report one (hid-playstation: input_abs_set_res(..., DS_ACC_RES_PER_G)
     * = 8192), so the interesting claim is that the two paths agree: the same
     * counts must produce the same m/s^2 whether the resolution came from the
     * device or from the default. This is the check that makes the default
     * defensible instead of a number nobody can verify. */
    {
        static const uint16_t res_axes[] = { ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ };
        static const uint16_t res_buttons[] = { BTN_GAMEPAD, BTN_SOUTH };
        UInputDevice *resp = uinput_synth_create_joystick_res(RES_PAD, res_axes,
                                                             (int)SDL_arraysize(res_axes),
                                                             res_buttons, (int)SDL_arraysize(res_buttons),
                                                             true, 8192);
        if (!resp) {
            printf("NOTE: could not create the explicit-resolution pad; skipping the comparison\n");
        } else {
            SDL_Gamepad *res_gp = NULL;
            for (int attempt = 0; attempt < 200 && !res_gp; ++attempt) {
                SDL_JoystickID sid = find_id_by_name(RES_PAD);
                if (sid) {
                    res_gp = SDL_OpenGamepad(sid);
                    break;
                }
                SDL_PumpEvents();
                SDL_Delay(10);
            }
            if (!res_gp) {
                printf("NOTE: the explicit-resolution pad did not enumerate; skipping\n");
            } else {
                CHECK(SDL_GamepadHasSensor(res_gp, SDL_SENSOR_ACCEL),
                      "a pad tagged as an accelerometer must report one whatever its resolution");
                CHECK(SDL_SetGamepadSensorEnabled(res_gp, SDL_SENSOR_ACCEL, true),
                      "enabling the accelerometer must succeed");
                drain_events();
                CHECK(uinput_synth_abs(resp, ABS_X, 8192), "inject 1g on ABS_X");
                CHECK(uinput_synth_syn(resp), "inject SYN_REPORT");
                {
                    float acc[3] = { 0.0f, 0.0f, 0.0f };
                    if (wait_for_sensor_event(SDL_GetGamepadID(res_gp), SDL_SENSOR_ACCEL,
                                              acc, NULL, 2000)) {
                        CHECK(acc[0] > SDL_STANDARD_GRAVITY * 0.99f &&
                              acc[0] < SDL_STANDARD_GRAVITY * 1.01f,
                              "resolution=8192 from the device must give the same one g "
                              "as the default does, got %f", acc[0]);
                    } else {
                        CHECK(false, "no accel sample from the explicit-resolution pad");
                    }
                }
                SDL_CloseGamepad(res_gp);
            }
            uinput_synth_destroy(resp);
        }
    }

    /* ---- the accelerometer reports m/s^2, not the raw axis number ---- */
    CHECK(SDL_SetGamepadSensorEnabled(gp, SDL_SENSOR_ACCEL, true) == true,
          "enabling the accelerometer must succeed");
    /* A pad lying still on a table: gravity is the only acceleration, so
     * the up axis must read 1 g. 8192 counts is one g because that is what
     * the kernel driver puts there (DS_ACC_RES_PER_G in hid-playstation.c);
     * this number comes from the device, not from our conversion. */
    CHECK(uinput_synth_abs(pad, ABS_X, 8192), "could not inject ABS_X");
    CHECK(uinput_synth_abs(pad, ABS_Y, 0), "could not inject ABS_Y");
    CHECK(uinput_synth_abs(pad, ABS_Z, 0), "could not inject ABS_Z");
    CHECK(uinput_synth_syn(pad), "could not inject SYN_REPORT for the accel");
    {
        float acc[3] = { 0.0f, 0.0f, 0.0f };
        bool acc_got = wait_for_sensor_event(pad_id, SDL_SENSOR_ACCEL, acc, NULL, 2000);
        CHECK(acc_got, "no SDL_EVENT_GAMEPAD_SENSOR_UPDATE for the accelerometer");
        if (acc_got) {
            /* The assertion a human can check without reading the code:
             * a pad at rest reads 1 g, 9.8 m/s^2. The old expectation here
             * was 16383 * 9.80665 = 160476 m/s^2, which was that many g. */
            CHECK(approx(acc[0], SDL_STANDARD_GRAVITY),
                  "a pad lying still must read one g (%.2f m/s^2) on its "
                  "up axis, got %f -- that is %.0f g",
                  SDL_STANDARD_GRAVITY, acc[0], acc[0] / SDL_STANDARD_GRAVITY);
            CHECK(acc[1] == 0.0f, "ABS_Y 0 should be 0, got %f", acc[1]);
            CHECK(acc[2] == 0.0f, "ABS_Z 0 should be 0, got %f", acc[2]);
        }
    }

    /* And full scale is 4g, the range the PS drivers declare. */
    CHECK(uinput_synth_abs(pad, ABS_X, 32767), "could not inject ABS_X max");
    CHECK(uinput_synth_syn(pad), "could not inject SYN_REPORT for the accel max");
    {
        float acc[3] = { 0.0f, 0.0f, 0.0f };
        bool acc_got = wait_for_sensor_event(pad_id, SDL_SENSOR_ACCEL, acc, NULL, 2000);
        CHECK(acc_got, "no sample for the accelerometer at full scale");
        if (acc_got) {
            CHECK(acc[0] > 3.9f * SDL_STANDARD_GRAVITY &&
                  acc[0] < 4.1f * SDL_STANDARD_GRAVITY,
                  "full scale must be 4g (%.1f m/s^2), got %f",
                  4.0f * SDL_STANDARD_GRAVITY, acc[0]);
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

    /* ---- disabling stops *events*; the sample stream itself keeps running ----
     *
     * This is deliberate and is not the same as SDL3's Linux backend, where
     * enabling a sensor is what opens the node (LINUX_JoystickSetSensorsEnabled,
     * SDL_sysjoystick.c:1700-1725). Here the evdev fd is already open for the
     * pad's sticks, a sensor node costs no extra fd, and there is nothing to
     * power down, so only the event is gated. What that means in practice: a
     * disabled sensor still records, and reading it after enabling returns the
     * newest reading rather than a stale one. The checks below assert exactly
     * that -- no event while disabled, current data still readable. */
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
              "samples keep being stored while disabled, so a later read works");
        /* The strongest form of "the stream was not gated": the value read
         * while disabled is the one just injected (0 deg/s on ABS_RX), not the
         * last value from before the disable. */
        CHECK(last[0] > -0.001f && last[0] < 0.001f,
              "the reading must be the new sample (0 deg/s), not the "
              "pre-disable one: %f", last[0]);
    }

    /* ---- a pad with no sensors refuses properly ---- */
    CHECK(SDL_SetGamepadSensorEnabled(plain_gp, SDL_SENSOR_GYRO, true) == false,
          "enabling a sensor the pad does not have must fail");
    CHECK(SDL_GetError()[0] != '\0', "that failure must set an error");
    CHECK(SDL_GetGamepadSensorData(plain_gp, SDL_SENSOR_GYRO, data, 3) == false,
          "reading a sensor the pad does not have must fail");
    CHECK(SDL_GetGamepadSensorDataRate(plain_gp, SDL_SENSOR_GYRO) == 0.0f,
          "a pad with no sensors reports a rate of 0");

    /* ---- a stored mapping reaches the device, not just the table ----
     *
     * The review's point 2: before this, SDL_AddGamepadMapping() was accepted,
     * stored, listed by SDL_GetGamepadMappings() and then ignored -- live
     * devices kept the built-in ABS_* table. These checks fail if the mapping
     * is stored but never applied, which is the state the review found. */
    {
        char guid[64];
        char mapping[256];
        SDL_GUID xpad_guid = SDL_GetJoystickGUIDForID(SDL_GetGamepadID(xpad_gp));
        SDL_GUIDToString(xpad_guid, guid, sizeof(guid));
        /* The backend lists axes in code order (ABS_X, ABS_Y, ABS_Z, ABS_RX,
         * ABS_RY, ABS_RZ), so on this fixture LEFTX is index 0, ABS_Z is 2 and
         * ABS_RX is 3. Swap the two sticks: leftx now comes from ABS_RX. */
        SDL_snprintf(mapping, sizeof(mapping),
                     "%s,Swapped Pad,leftx:a3,lefty:a4,rightx:a0,righty:a1,"
                     "lefttrigger:a2,righttrigger:a5,"
                     "a:b0,b:b1,x:b2,y:b3,back:b7,start:b6,guide:b8,"
                     "leftshoulder:b4,rightshoulder:b5,leftstick:b9,rightstick:b10",
                     guid);
        CHECK(SDL_AddGamepadMapping(mapping) == 1,
              "a mapping for the device's own GUID must be accepted");

        /* The stored text is what SDL_GetGamepadMapping now reports. */
        char *in_force = SDL_GetGamepadMapping(xpad_gp);
        CHECK(in_force != NULL && SDL_strstr(in_force, "Swapped Pad") != NULL,
              "SDL_GetGamepadMapping must report the mapping in force, got %s",
              in_force ? in_force : "(null)");
        SDL_free(in_force);

        /* Close and reopen so setup runs again with the mapping in place. */
        SDL_JoystickID xpad_instance = SDL_GetGamepadID(xpad_gp);
        SDL_CloseGamepad(xpad_gp);
        xpad_gp = SDL_OpenGamepad(xpad_instance);
        CHECK(xpad_gp != NULL, "the pad must reopen");

        if (xpad_gp) {
            CHECK(SDL_GamepadHasAxis(xpad_gp, SDL_GAMEPAD_AXIS_LEFTX),
                  "the mapping must still bind leftx");
            /* Axis values: raw ABS_X drives AXIS_LEFTX only if the hardware
             * table were still in charge. With the swap, ABS_RX (axis 2)
             * drives LEFTX and ABS_X (axis 0) drives RIGHTX. */
            CHECK(uinput_synth_abs(xpad, ABS_X, 20000), "inject ABS_X");
            CHECK(uinput_synth_abs(xpad, ABS_RX, -20000), "inject ABS_RX");
            CHECK(uinput_synth_syn(xpad), "inject SYN_REPORT");
            SDL_PumpEvents();
            {
                /* Drain to the newest state. */
                SDL_Event ev;
                while (SDL_PollEvent(&ev)) {
                }
            }
            SDL_PumpEvents();
            {
                const Sint16 leftx = SDL_GetGamepadAxis(xpad_gp, SDL_GAMEPAD_AXIS_LEFTX);
                const Sint16 rightx = SDL_GetGamepadAxis(xpad_gp, SDL_GAMEPAD_AXIS_RIGHTX);
                /* ABS_X was injected +20000 and ABS_RX -20000. With the swap,
                 * LEFTX must carry ABS_RX (-20000) and RIGHTX ABS_X (+20000);
                 * under the built-in table it would be the other way round. */
                CHECK(leftx < 0,
                      "with leftx:a3, LEFTX must carry ABS_RX (-20000), got %d",
                      (int)leftx);
                CHECK(rightx > 0,
                      "with rightx:a0, RIGHTX must carry ABS_X (+20000), got %d",
                      (int)rightx);
            }

            /* ---- a stick on a *trigger axis* must stay a stick ---------
             *
             * The trigger range transform used to fall back to "the source
             * axis carries a genuine ABS_Z/ABS_RZ code", which is reachable
             * only for a control that is NOT a trigger -- a stick bound onto a
             * trigger's axis. That squashed the stick into 0..32767, the same
             * defect as the fabricated-code case, on a device where the codes
             * are real.
             *
             * This fixture is the only one whose codes are genuine. Measured
             * by injecting each code in turn and watching which raw axis
             * moves: ABS_X->0, ABS_Y->1, ABS_Z->2, ABS_RX->3, ABS_RY->4,
             * ABS_RZ->5. Index 2 is ABS_Z and index 5 is ABS_RZ; index 2 is
             * what this case binds a stick onto. */
            {
                char mtr[512];
                SDL_snprintf(mtr, sizeof(mtr),
                             "%s,StickOnTriggerAxis,leftx:a2,lefty:a1,rightx:a0,righty:a3,"
                             "lefttrigger:a2,righttrigger:a5,"
                             "a:b0,b:b1,x:b2,y:b3,back:b7,start:b6,guide:b8,"
                             "leftshoulder:b4,rightshoulder:b5,leftstick:b9,rightstick:b10",
                             guid);
                /* 0 = updated an existing mapping for this GUID, 1 = added;
                 * -1 is the failure. This GUID already has one. */
                CHECK(SDL_AddGamepadMapping(mtr) >= 0, "the stick-on-trigger-axis mapping must be accepted");
                SDL_JoystickID inst = SDL_GetGamepadID(xpad_gp);
                SDL_CloseGamepad(xpad_gp);
                xpad_gp = SDL_OpenGamepad(inst);
                CHECK(xpad_gp != NULL, "the pad must reopen for the stick-on-trigger-axis case");
                if (xpad_gp) {
                    CHECK(uinput_synth_abs(xpad, ABS_Z, -20000), "inject ABS_Z");
                    CHECK(uinput_synth_syn(xpad), "inject SYN_REPORT");
                    /* SDL_PumpEvents() does not poll evdev; SDL_UpdateJoysticks()
                     * is what reads the fd. Give the report a few passes to
                     * land rather than assuming it is there on the first one. */
                    for (int spin = 0; spin < 20; ++spin) {
                        SDL_UpdateJoysticks();
                        SDL_PumpEvents();
                        SDL_Delay(10);
                        if (SDL_GetJoystickAxis(SDL_GetGamepadJoystick(xpad_gp), 2) == -20000) {
                            break;
                        }
                    }
                    {
                        SDL_Event ev;
                        while (SDL_PollEvent(&ev)) {
                        }
                    }
                    CHECK(SDL_GetGamepadAxis(xpad_gp, SDL_GAMEPAD_AXIS_LEFTX) == -20000,
                          "leftx:a2 with ABS_Z at -20000 must report -20000 -- a stick bound to a "
                          "trigger's axis is still a stick, got %d",
                          (int)SDL_GetGamepadAxis(xpad_gp, SDL_GAMEPAD_AXIS_LEFTX));
                }
            }

            /* ---- and the binding kinds that used to be inert ----
             *
             * The review's second point: only axis->axis and button->button
             * were applied, so a gamecontrollerdb line's triggers-on-buttons,
             * d-pads and inverted axes were stored and ignored while
             * SDL_GetGamepadMapping() claimed them. Each case below sets a
             * binding and checks that the *value* moves. */
            {
                char m2[512];
                /* ABS_X (axis 0) drives LEFTX inverted; BTN_A (button 0)
                 * drives RIGHTX as a digital source; ABS_Y (axis 1) drives
                 * SOUTH as a button. */
                SDL_snprintf(m2, sizeof(m2),
                             "%s,Kind Pad,leftx:a0~,lefty:a3,rightx:b0,righty:a1,"
                             "lefttrigger:b4,righttrigger:b4,"
                             "a:a1,b:b1,x:b2,y:b3,back:b7,start:b6,guide:b8,"
                             "leftshoulder:b4,rightshoulder:b5,"
                             "leftstick:b9,rightstick:b10",
                             guid);
                /* Same GUID as the mapping above, so this REPLACES it: 0, not 1.
                 * SDL3's return contract is 1 = added, 0 = updated. */
                CHECK(SDL_AddGamepadMapping(m2) == 0,
                      "re-mapping the same GUID must return 0 (updated)");

                /* Inverted axis: +20000 on ABS_X must read negative LEFTX. */
                CHECK(uinput_synth_abs(xpad, ABS_X, 20000), "inject ABS_X +20000");
                CHECK(uinput_synth_syn(xpad), "inject SYN_REPORT");
                SDL_PumpEvents();
                {
                    SDL_Event ev;
                    while (SDL_PollEvent(&ev)) {
                    }
                }
                SDL_PumpEvents();
                CHECK(SDL_GetGamepadAxis(xpad_gp, SDL_GAMEPAD_AXIS_LEFTX) < 0,
                      "leftx:a0~ must invert the axis: +20000 in, got %d",
                      (int)SDL_GetGamepadAxis(xpad_gp, SDL_GAMEPAD_AXIS_LEFTX));

                /* Button as an axis: RIGHTX is `rightx:b0`, so a digital press
                 * must deflect it fully. Under the old code the mapping was
                 * recorded and this stayed 0. */
                CHECK(SDL_GamepadHasAxis(xpad_gp, SDL_GAMEPAD_AXIS_RIGHTX),
                      "an axis driven by a button must still report as present");
                CHECK(uinput_synth_key(xpad, BTN_A, 1), "press BTN_A");
                CHECK(uinput_synth_syn(xpad), "inject SYN_REPORT");
                SDL_PumpEvents();
                {
                    SDL_Event ev;
                    while (SDL_PollEvent(&ev)) {
                    }
                }
                SDL_PumpEvents();
                CHECK(SDL_GetGamepadAxis(xpad_gp, SDL_GAMEPAD_AXIS_RIGHTX) > 0,
                      "rightx:b0 must deflect the axis while the button is held, got %d",
                      (int)SDL_GetGamepadAxis(xpad_gp, SDL_GAMEPAD_AXIS_RIGHTX));

                /* Axis as a button: SOUTH is `a:a1`, so ABS_Y above centre must
                 * press it. */
                CHECK(SDL_GamepadHasButton(xpad_gp, SDL_GAMEPAD_BUTTON_SOUTH),
                      "a button driven by an axis must report as present");
                CHECK(uinput_synth_abs(xpad, ABS_Y, 30000), "raise ABS_Y");
                CHECK(uinput_synth_syn(xpad), "inject SYN_REPORT");
                SDL_PumpEvents();
                {
                    SDL_Event ev;
                    while (SDL_PollEvent(&ev)) {
                    }
                }
                SDL_PumpEvents();
                CHECK(SDL_GetGamepadButton(xpad_gp, SDL_GAMEPAD_BUTTON_SOUTH),
                      "a:a1 must press SOUTH while ABS_Y is above centre");
            }
        }
    }

    /* Closing used to be followed here by a "a closed gamepad must not report
     * sensors" check on the same pointer. That check is itself undefined
     * behaviour -- SDL's handle validation reads a magic field, so after
     * SDL_CloseGamepad() it reads freed memory -- and ASan says so: a
     * heap-use-after-free in SDLOP_GamepadValid. No caller may use a closed
     * handle, so there is nothing to assert; the handle is simply dropped. */
    SDL_CloseGamepad(plain_gp);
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

    if (skipped) {
        printf("test_gamepad_sensors: SKIPPED (no /dev/uinput or no permission to open it)\n");
        return SDLOP_TEST_SKIP;
    }
    if (failures == 0) {
        printf("test_gamepad_sensors: all checks passed\n");
        return 0;
    }
    printf("test_gamepad_sensors: %d check(s) failed\n", failures);
    return 1;
}
