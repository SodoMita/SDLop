/*
  SDLop test: DualShock 4 / DualSense HID report parsing.

  This is the part of the hidraw work that can be verified without hardware.
  A hidraw device cannot be synthesised here (uinput only makes evdev nodes,
  and uhid is absent from this kernel), so the parsers are pure functions and
  this drives them with reports assembled from the byte offsets documented in
  sdlop_hidraw_ps.c, which in turn come from SDL's own PS4/PS5 drivers.

  The point is not merely "the code runs": each assertion pins a specific
  decoding decision, and a sign error, a swapped nibble or a wrong offset
  would fail it.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include <SDL3/SDL.h>
#include <SDL3/SDL_gamepad.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "internal/sdlop_hidraw_ps.h"

static int failures;

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fprintf(stderr, "\n");                               \
            failures++;                                          \
        }                                                        \
    } while (0)

#define CHECK_NEAR(a, b, eps, ...)                                             \
    do {                                                                       \
        if (fabsf((float)(a) - (float)(b)) > (eps)) {                          \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
            fprintf(stderr, __VA_ARGS__);                                      \
            fprintf(stderr, " (got %f, expected %f)\n", (double)(a), (double)(b)); \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* ---- helpers to build a report ----------------------------------------- */

static void store16(Uint8 *p, Sint16 v)
{
    Uint16 u = (Uint16)v;
    p[0] = (Uint8)(u & 0xff);
    p[1] = (Uint8)((u >> 8) & 0xff);
}

/* DS4 payload field offsets, repeated here so the test does not inherit a typo
 * from the implementation it is checking. */
#define T_DS4_AXES     0
#define T_DS4_BUTTONS  4
#define T_DS4_TRIGGERS 7
#define T_DS4_GYRO     13
#define T_DS4_ACCEL    19
#define T_DS4_TOUCH1   33
#define T_DS4_TOUCH2   37

#define T_DS5_AXES     0
#define T_DS5_TRIGGERS 4
#define T_DS5_BUTTONS  7
#define T_DS5_GYRO     15
#define T_DS5_ACCEL    21
#define T_DS5_TOUCH1   32
#define T_DS5_TOUCH2   36

/*
  Build a DS4 report. `report[0]` is the id, then the payload, so a field at
  payload offset N lives at report[1 + N].
*/
static void build_ds4(Uint8 *report, int *size, Uint8 id, Uint8 lx, Uint8 ly, Uint8 rx, Uint8 ry,
                      Uint8 buttons0, Uint8 buttons1, Uint8 buttons2, Uint8 lt, Uint8 rt,
                      Sint16 gx, Sint16 gy, Sint16 gz, Sint16 ax, Sint16 ay, Sint16 az)
{
    memset(report, 0, 64);
    report[0] = id;
    report[1 + T_DS4_AXES + 0] = lx;
    report[1 + T_DS4_AXES + 1] = ly;
    report[1 + T_DS4_AXES + 2] = rx;
    report[1 + T_DS4_AXES + 3] = ry;
    report[1 + T_DS4_BUTTONS + 0] = buttons0;
    report[1 + T_DS4_BUTTONS + 1] = buttons1;
    report[1 + T_DS4_BUTTONS + 2] = buttons2;
    report[1 + T_DS4_TRIGGERS + 0] = lt;
    report[1 + T_DS4_TRIGGERS + 1] = rt;
    store16(report + 1 + T_DS4_GYRO + 0, gx);
    store16(report + 1 + T_DS4_GYRO + 2, gy);
    store16(report + 1 + T_DS4_GYRO + 4, gz);
    store16(report + 1 + T_DS4_ACCEL + 0, ax);
    store16(report + 1 + T_DS4_ACCEL + 2, ay);
    store16(report + 1 + T_DS4_ACCEL + 4, az);
    /* Both fingers released. */
    report[1 + T_DS4_TOUCH1] = 0x80;
    report[1 + T_DS4_TOUCH2] = 0x80;
    *size = 64; /* a real enhanced USB state packet is 64 bytes */
}

/* Build a DualSense state report.
 *
 * `bt` picks the transport, and the two are NOT interchangeable: 0x31 is the
 * Bluetooth report and carries one extra leading byte, so its payload starts
 * at 2, while the USB report is 0x01 with its payload at 1. The first version
 * of this fixture wrote a USB layout behind a 0x31 id -- the same mistake the
 * DS4 parser and its test both made -- so both transports are built and
 * checked separately now. */
static void build_ds5(Uint8 *report, int *size, bool bt,
                      Uint8 lx, Uint8 ly, Uint8 rx, Uint8 ry,
                      Uint8 lt, Uint8 rt, Uint8 buttons0, Uint8 buttons1, Uint8 buttons2,
                      Sint16 gx, Sint16 gy, Sint16 gz, Sint16 ax, Sint16 ay, Sint16 az)
{
    const int o = bt ? 2 : 1;

    memset(report, 0, 128);
    report[0] = bt ? 0x31 : 0x01;
    report[o + T_DS5_AXES + 0] = lx;
    report[o + T_DS5_AXES + 1] = ly;
    report[o + T_DS5_AXES + 2] = rx;
    report[o + T_DS5_AXES + 3] = ry;
    report[o + T_DS5_TRIGGERS + 0] = lt;
    report[o + T_DS5_TRIGGERS + 1] = rt;
    report[o + T_DS5_BUTTONS + 0] = buttons0;
    report[o + T_DS5_BUTTONS + 1] = buttons1;
    report[o + T_DS5_BUTTONS + 2] = buttons2;
    store16(report + o + T_DS5_GYRO + 0, gx);
    store16(report + o + T_DS5_GYRO + 2, gy);
    store16(report + o + T_DS5_GYRO + 4, gz);
    store16(report + o + T_DS5_ACCEL + 0, ax);
    store16(report + o + T_DS5_ACCEL + 2, ay);
    store16(report + o + T_DS5_ACCEL + 4, az);
    report[o + T_DS5_TOUCH1] = 0x80;
    report[o + T_DS5_TOUCH2] = 0x80;
    *size = bt ? 78 : 64;
}

static void set_touch(Uint8 *report, int payload_start, int counter_off, int x, int y, bool down)
{
    /* counter byte: high bit clear when down, low 7 bits are a counter */
    report[payload_start + counter_off] = down ? 0x01 : 0x81;
    report[payload_start + counter_off + 1] = (Uint8)(x & 0xff);
    report[payload_start + counter_off + 2] = (Uint8)((x >> 8) & 0x0f) | (Uint8)((y & 0x0f) << 4);
    report[payload_start + counter_off + 3] = (Uint8)((y >> 4) & 0xff);
}

int main(int argc, char **argv)
{
    /* Large enough for the 78-byte Bluetooth packets and for build_ds5's
     * zero-fill, which covers the whole buffer. */
    Uint8 report[128];
    int size;
    SDLop_PS_State st;

    (void)argc;
    (void)argv;

    /* ---- 1. identification -------------------------------------------- */
    CHECK(SDLOP_PS_Identify(0x054c, 0x05c4) == SDLOP_PS_DS4, "DS4 0x05c4 must be recognised");
    CHECK(SDLOP_PS_Identify(0x054c, 0x09cc) == SDLOP_PS_DS4, "DS4 0x09cc must be recognised");
    CHECK(SDLOP_PS_Identify(0x054c, 0x0ba0) == SDLOP_PS_DS4, "the DS4 dongle must be recognised");
    CHECK(SDLOP_PS_Identify(0x054c, 0x0ce6) == SDLOP_PS_DS5, "DualSense 0x0ce6 must be recognised");
    CHECK(SDLOP_PS_Identify(0x054c, 0x1234) == SDLOP_PS_NONE, "an unknown Sony product must be ignored");
    CHECK(SDLOP_PS_Identify(0x045e, 0x05c4) == SDLOP_PS_NONE,
          "a non-Sony vendor must be ignored even with a colliding product id");

    /* ---- 2. DS4 axes and triggers ------------------------------------- */
    build_ds4(report, &size, 0x01,
              0x00, 0x80, 0xff, 0x40, 0x08, 0x00, 0x00, 0x00, 0x00,
              0, 0, 0, 0, 0, 0);
    CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "the DS4 report must parse");
    CHECK(st.num_axes == 6, "the DS4 reports six axes, got %d", st.num_axes);
    CHECK(st.axes[0] == -32768, "stick byte 0x00 must be -32768, got %d", st.axes[0]);
    /* Note: 0x80 maps to 128, not exactly 0. That is SDL's own arithmetic
     * (128 * 257 - 32768 == 128) and the reason it does not matter is that
     * SDL_GetJoystickAxis reports an SDL_JoystickAxis for games to apply dead
     * zones to; the raw byte is never centred exactly. Asserting 0 here would
     * be asserting a different function than the one SDL uses. */
    CHECK(st.axes[1] == 128, "stick byte 0x80 must be 128 by SDL's scaling, got %d", st.axes[1]);
    CHECK(st.axes[2] == 32767, "stick byte 0xff must be 32767, got %d", st.axes[2]);
    CHECK(st.axes[3] == (0x40 * 257) - 32768, "stick byte 0x40 must scale linearly, got %d", st.axes[3]);

    /* Triggers scale the same way, and 0 maps to the bottom, not the middle. */
    build_ds4(report, &size, 0x01, 0x80, 0x80, 0x80, 0x80, 0x08, 0x00, 0x00, 0x00, 0xff,
              0, 0, 0, 0, 0, 0);
    CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "the DS4 report must parse");
    CHECK(st.axes[4] == -32768, "trigger byte 0x00 must be -32768, got %d", st.axes[4]);
    CHECK(st.axes[5] == 32767, "trigger byte 0xff must be 32767, got %d", st.axes[5]);

    /* ---- 3. DS4 buttons, hat and the touchpad click -------------------- */
    /* 0x20 = face 0x2 (SOUTH) with hat 0 (up). */
    build_ds4(report, &size, 0x01, 0x80, 0x80, 0x80, 0x80, 0x20, 0x01, 0x02, 0x00, 0x00,
              0, 0, 0, 0, 0, 0);
    CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "the DS4 report must parse");
    CHECK(st.buttons[SDL_GAMEPAD_BUTTON_SOUTH], "face bit 0x02 must be SOUTH");
    CHECK(!st.buttons[SDL_GAMEPAD_BUTTON_WEST], "face bit 0x01 must not be set");
    CHECK(st.buttons[SDL_GAMEPAD_BUTTON_LEFT_SHOULDER], "0x01 in byte 1 must be the left shoulder");
    CHECK(st.buttons[SDL_GAMEPAD_BUTTON_TOUCHPAD], "0x02 in byte 2 must be the touchpad click");
    CHECK(!st.buttons[SDL_GAMEPAD_BUTTON_GUIDE], "0x01 in byte 2 must not be set");
    CHECK(st.hat == SDL_HAT_UP, "Sony hat 0 must be SDL_HAT_UP, got 0x%02x", st.hat);

    /* Every hat value, since the encoding runs clockwise and is not SDL's. */
    {
        static const Uint8 ps_hat[9] = { 0, 1, 2, 3, 4, 5, 6, 7, 8 };
        static const Uint8 expect[9] = {
            SDL_HAT_UP, SDL_HAT_RIGHTUP, SDL_HAT_RIGHT, SDL_HAT_RIGHTDOWN, SDL_HAT_DOWN,
            SDL_HAT_LEFTDOWN, SDL_HAT_LEFT, SDL_HAT_LEFTUP, SDL_HAT_CENTERED
        };
        for (int i = 0; i < 9; ++i) {
            build_ds4(report, &size, 0x01, 0x80, 0x80, 0x80, 0x80, ps_hat[i], 0x00, 0x00, 0, 0,
                      0, 0, 0, 0, 0, 0);
            CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "hat report must parse");
            CHECK(st.hat == expect[i], "Sony hat %d must map to SDL hat 0x%02x, got 0x%02x",
                  ps_hat[i], expect[i], st.hat);
        }
    }

    /* ---- 4. DS4 gyro and accelerometer scaling ------------------------ */
    /* Full-scale-ish values, checked against the documented resolution: the
     * DS4 gyro is 16 units per degree/s and the accel 8192 units per g. */
    build_ds4(report, &size, 0x01, 0x80, 0x80, 0x80, 0x80, 0x08, 0x00, 0x00, 0x00, 0x00,
              16, 0, -16, 8192, 0, -8192);
    CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "the DS4 report must parse");
    CHECK(st.has_gyro, "the enhanced DS4 report must carry a gyro");
    CHECK(st.has_accel, "the enhanced DS4 report must carry an accelerometer");
    CHECK_NEAR(st.gyro[0], SDL_PI_F / 180.0f, 1e-5f,
               "16 gyro units must be one degree/s in rad/s");
    CHECK_NEAR(st.gyro[1], 0.0f, 1e-6f, "a zero gyro sample must be 0 rad/s");
    CHECK_NEAR(st.gyro[2], -(SDL_PI_F / 180.0f), 1e-5f,
               "a negative gyro sample must keep its sign");
    CHECK_NEAR(st.accel[0], SDL_STANDARD_GRAVITY, 1e-3f,
               "8192 accel units must be one g in m/s^2");
    CHECK_NEAR(st.accel[2], -SDL_STANDARD_GRAVITY, 1e-3f,
               "a negative accel sample must keep its sign");

    /* ---- 5. DS4 touchpad: 12-bit packing and the down flag ------------- */
    {
        /* x = 960 (half of 1920), y = 460 (half of 920) */
        set_touch(report, 1, T_DS4_TOUCH1, 960, 460, true);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "the DS4 report must parse");
        CHECK(st.has_touchpad, "the enhanced DS4 report must carry a touchpad");
        CHECK(st.num_touch_fingers == 2, "the DS4 touchpad has two finger slots, got %d",
              st.num_touch_fingers);
        CHECK(st.touch[0].down, "a clear high bit must mean the finger is down");
        CHECK_NEAR(st.touch[0].x, 0.5f, 2e-3f, "x=960 must be half way across, got %f", st.touch[0].x);
        CHECK_NEAR(st.touch[0].y, 0.5f, 2e-3f, "y=460 must be half way down, got %f", st.touch[0].y);

        /* A set high bit lifts the finger. */
        set_touch(report, 1, T_DS4_TOUCH1, 960, 460, false);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "the DS4 report must parse");
        CHECK(!st.touch[0].down, "a set high bit must mean the finger is up");

        /* The 12-bit split must survive a value whose high nibble is set:
         * x = 0xf5a exercises both the low byte and the nibble. */
        set_touch(report, 1, T_DS4_TOUCH1, 0xf5a, 0xabc, true);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "the DS4 report must parse");
        CHECK_NEAR(st.touch[0].x, 0xf5a * 5.20833333e-4f, 1e-3f,
                   "a 12-bit x must decode from both halves");
        CHECK_NEAR(st.touch[0].y, 0xabc * 1.08695652e-3f, 1e-3f,
                   "a 12-bit y must decode from both halves");

        /* The two fingers are independent. */
        set_touch(report, 1, T_DS4_TOUCH1, 100, 100, true);
        set_touch(report, 1, T_DS4_TOUCH2, 1800, 900, false);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st), "the DS4 report must parse");
        CHECK(st.touch[0].down && !st.touch[1].down,
              "the two touch slots must be decoded independently");
    }

    /* ---- 6. Bluetooth report id ---------------------------------------
     *
     * A Bluetooth DS4 report is NOT the USB report with a different id: it
     * carries two extra bytes after the id, so the same state packet starts at
     * offset 3 rather than 1 (SDL_hidapi_ps4.c parses from data[3] and says so
     * in a comment). This builds a real Bluetooth report -- id, two filler
     * bytes, then the packet -- and asserts the decoder finds the sticks where
     * they actually are.
     *
     * An earlier version of the parser used offset 1 for both, which read the
     * whole packet two bytes early and produced perfect-looking nonsense.
     */
    {
        Uint8 bt[80];
        int bt_size = 78; /* a real Bluetooth state packet is 78 bytes */

        memset(bt, 0, sizeof(bt));
        bt[0] = 0x11;
        /* The two Bluetooth-only bytes. */
        bt[1] = 0xc0;
        bt[2] = 0x00;
        /* The state packet, laid out exactly as the USB one. */
        bt[3 + T_DS4_AXES + 0] = 0x80;   /* left X centred */
        bt[3 + T_DS4_AXES + 1] = 0x00;   /* left Y at minimum */
        bt[3 + T_DS4_AXES + 2] = 0xff;   /* right X at maximum */
        bt[3 + T_DS4_BUTTONS + 0] = 0x20; /* SOUTH, hat up */
        bt[3 + T_DS4_BUTTONS + 1] = 0x01; /* left shoulder */
        bt[3 + T_DS4_TRIGGERS + 0] = 0xff;
        store16(bt + 3 + T_DS4_GYRO + 0, 16);   /* one degree/s */
        store16(bt + 3 + T_DS4_ACCEL + 2, 8192); /* one g on Y */
        bt[3 + T_DS4_TOUCH1] = 0x80;
        bt[3 + T_DS4_TOUCH2] = 0x80;

        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, bt, bt_size, &st),
              "report id 0x11 is the Bluetooth DS4 state report and must parse");
        CHECK(st.axes[0] == 128, "BT left X must come from offset 3, got %d", st.axes[0]);
        CHECK(st.axes[1] == -32768, "BT left Y must come from offset 3, got %d", st.axes[1]);
        CHECK(st.axes[2] == 32767, "BT right X must come from offset 3, got %d", st.axes[2]);
        CHECK(st.buttons[SDL_GAMEPAD_BUTTON_SOUTH], "BT face buttons must come from offset 3");
        CHECK(st.buttons[SDL_GAMEPAD_BUTTON_LEFT_SHOULDER], "BT shoulders must come from offset 3");
        CHECK(st.hat == SDL_HAT_UP, "BT hat must come from offset 3, got 0x%02x", st.hat);
        CHECK(st.axes[4] == 32767, "BT left trigger must come from offset 3, got %d", st.axes[4]);
        CHECK_NEAR(st.gyro[0], SDL_PI_F / 180.0f, 1e-5f, "BT gyro must come from offset 3");
        CHECK_NEAR(st.accel[1], SDL_STANDARD_GRAVITY, 1e-3f, "BT accel must come from offset 3");
    }

    /* A report id that is not a state report must be refused, not misread. */
    report[0] = 0x05;
    CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, report, size, &st) == false,
          "the calibration feature report must not be parsed as state");

    /* ---- 7. short reports --------------------------------------------- */
    {
        Uint8 tiny[3] = { 0x01, 0x00, 0x00 };
        Uint8 mid[12];
        Uint8 ds5short[12];

        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, tiny, (int)sizeof(tiny), &st) == false,
              "a truncated DS4 report must be refused, not read past its end");

        /* 10 bytes is the real "simple" report length: it carries the sticks
         * and buttons but no IMU. It is refused here because this parser only
         * decodes the enhanced state packet; what it must not do is invent
         * axes from bytes that are not present. */
        memset(mid, 0x55, sizeof(mid));
        mid[0] = 0x01;
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, mid, 10, &st) == false,
              "a report too short for its axes must be refused, not decoded into fabricated values");

        memset(ds5short, 0x55, sizeof(ds5short));
        ds5short[0] = 0x31;
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5, ds5short, 10, &st) == false,
              "a short DS5 report must be refused as well");
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, NULL, 10, &st) == false,
              "a null report must be refused");
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, tiny, 0, &st) == false,
              "a zero-length report must be refused");
    }

    /* ---- 7b. SDL's acceptance rule, length by length -------------------- *
     *
     * HIDAPI_DriverPS4_IsPacketValid accepts a 0x01 packet only at 10 bytes
     * (simple mode) or at 64+ bytes with the dongle's "no pad connected" bit
     * clear, and a 0x11 packet only at 78+ bytes with bit 0x80 of byte 1 set.
     * This parser decodes only the enhanced packets, so it must say no to
     * every length below the enhanced one -- a 26-byte 0x01 report has no IMU
     * in it at all. */
    {
        Uint8 buf[128];
        int len;

        memset(buf, 0, sizeof(buf));
        buf[0] = 0x01;
        for (len = 0; len < 128; ++len) {
            bool parsed = SDLOP_PS_ParseReport(SDLOP_PS_DS4, buf, len, &st);
            if (len < 64) {
                CHECK(!parsed, "a %d-byte 0x01 report must be refused", len);
            } else {
                CHECK(parsed, "a %d-byte 0x01 report must parse", len);
            }
        }

        /* The dongle marks "no pad behind me" in bit 0x04 of byte 31. */
        memset(buf, 0, sizeof(buf));
        buf[0] = 0x01;
        buf[31] = 0x04;
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, buf, 64, &st) == false,
              "a dongle report saying no pad is connected must be refused");
        buf[31] = 0x00;
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, buf, 64, &st) == true,
              "the same report with a pad connected must parse");

        /* Bluetooth: 78 bytes *and* the data-present bit. */
        memset(buf, 0, sizeof(buf));
        buf[0] = 0x11;
        buf[1] = 0x80;
        for (len = 0; len < 128; ++len) {
            bool parsed = SDLOP_PS_ParseReport(SDLOP_PS_DS4, buf, len, &st);
            if (len < 78) {
                CHECK(!parsed, "a %d-byte 0x11 report must be refused", len);
            } else {
                CHECK(parsed, "a %d-byte 0x11 report must parse", len);
            }
        }
        memset(buf, 0, sizeof(buf));
        buf[0] = 0x11;
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS4, buf, 78, &st) == false,
              "a Bluetooth report without the data-present bit must be refused");
    }

    /* ---- 8. DualSense ------------------------------------------------- *
     *
     * Built once per transport. 0x01 is USB with the payload at 1; 0x31 is
     * Bluetooth with one extra byte, so its payload starts at 2. Getting this
     * backwards shifts every field by a byte and still looks like plausible
     * controller data, which is exactly how the DS4 version of this bug
     * survived a test written from the same wrong assumption. */
    for (int bt = 0; bt <= 1; ++bt) {
        const int o = bt ? 2 : 1;

        build_ds5(report, &size, bt != 0,
                  0x00, 0x80, 0xff, 0x80, 0x00, 0xff, 0x28, 0x01, 0x04,
                  1024, 0, -1024, 8192, 0, -8192);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5, report, size, &st),
              "the %s DS5 report must parse", bt ? "Bluetooth" : "USB");
        CHECK(st.axes[0] == -32768, "DS5 stick 0x00 must be -32768, got %d", st.axes[0]);
        CHECK(st.axes[1] == 128, "DS5 stick 0x80 must be 128 by SDL's scaling, got %d", st.axes[1]);
        CHECK(st.axes[2] == 32767, "DS5 stick 0xff must be 32767, got %d", st.axes[2]);
        CHECK(st.buttons[SDL_GAMEPAD_BUTTON_SOUTH], "DS5 face bit 0x02 must be SOUTH");
        CHECK(!st.buttons[SDL_GAMEPAD_BUTTON_NORTH], "DS5 face bit 0x08 must not be set for 0x28");
        CHECK(st.buttons[SDL_GAMEPAD_BUTTON_LEFT_SHOULDER], "DS5 0x01 in byte 1 must be the left shoulder");
        CHECK(st.buttons[SDL_GAMEPAD_BUTTON_MISC1], "DS5 0x04 in byte 2 must be the microphone button");
        CHECK(!st.buttons[SDL_GAMEPAD_BUTTON_TOUCHPAD], "0x04 in byte 2 must not set the touchpad click");
        CHECK(st.hat == SDL_HAT_CENTERED, "DS5 hat 0x08 must be centred, got 0x%02x", st.hat);

        /* The DualSense gyro is 1024 units per degree/s, 64x the DS4's, so the
         * same numeric sample must decode to a different rate. */
        CHECK(st.has_gyro && st.has_accel, "the DS5 report must carry IMU data");
        CHECK_NEAR(st.gyro[0], (SDL_PI_F / 180.0f), 1e-5f,
                   "1024 DS5 gyro units must be one degree/s in rad/s");
        CHECK_NEAR(st.accel[0], SDL_STANDARD_GRAVITY, 1e-3f,
                   "8192 DS5 accel units must be one g");
        CHECK_NEAR(st.accel[2], -SDL_STANDARD_GRAVITY, 1e-3f, "the DS5 accel sign must survive");

        /* DS5 touchpad uses a different Y scale from the DS4 (1/1070 vs 1/920). */
        set_touch(report, o, T_DS5_TOUCH1, 960, 535, true);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5, report, size, &st),
              "the %s DS5 report must parse", bt ? "Bluetooth" : "USB");
        CHECK(st.has_touchpad, "the DS5 report must carry a touchpad");
        CHECK_NEAR(st.touch[0].x, 0.5f, 2e-3f, "DS5 x=960 must be half way across, got %f", st.touch[0].x);
        CHECK_NEAR(st.touch[0].y, 0.5f, 2e-3f, "DS5 y=535 must be half way down, got %f", st.touch[0].y);
    }

    /* The DS5 sends a 10-byte simple 0x01 report with no IMU in it;
     * HIDAPI_DriverPS5_HandleSimpleStatePacket treats 10 and 78 as simple.
     * Decoding one as an enhanced packet would report trigger bytes as gyro. */
    {
        Uint8 simple[10];

        memset(simple, 0x55, sizeof(simple));
        simple[0] = 0x01;
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5, simple, (int)sizeof(simple), &st) == false,
              "the 10-byte DS5 simple report must be refused rather than misread");

        /* A 0x31 shorter than a real Bluetooth packet is not a state packet. */
        memset(report, 0, sizeof(report));
        report[0] = 0x31;
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5, report, 40, &st) == false,
              "a short 0x31 report must be refused");
    }

    /* ---- 9. the enhanced-mode output report --------------------------- */
    {
        Uint8 out[64];
        int n;

        n = SDLOP_PS_OutputInit(SDLOP_PS_DS4, out, (int)sizeof(out));
        CHECK(n == 6, "the DS4 init report is 6 bytes, got %d", n);
        CHECK(out[0] == 0x05 && out[1] == 0xff, "the DS4 init report must be 05 ff ..., got %02x %02x",
              out[0], out[1]);
        CHECK(SDLOP_PS_OutputInit(SDLOP_PS_DS4, out, 2) == 0,
              "a buffer too small for the DS4 init report must be refused, not overrun");

        n = SDLOP_PS_OutputInit(SDLOP_PS_DS5, out, (int)sizeof(out));
        CHECK(n == 49, "the DS5 init report is 49 bytes, got %d", n);
        CHECK(out[0] == 0x02 && out[1] == 0x03,
              "the DS5 init report must request effects and haptics, got %02x %02x", out[0], out[1]);
        CHECK(SDLOP_PS_OutputInit(SDLOP_PS_DS5, out, 10) == 0,
              "a buffer too small for the DS5 init report must be refused");

        CHECK(SDLOP_PS_OutputInit(SDLOP_PS_NONE, out, (int)sizeof(out)) == 0,
              "an unknown model must not produce an init report");
    }

    /* ---- 10. the init report is bus-aware ------------------------------ *
     *
     * On Bluetooth a DS4 is not sent the USB enhanced-mode report: SDL reads a
     * report first and only asks for enhanced mode if the pad is still sending
     * simple ones, and the USB effect report is not a valid BT packet. Writing
     * it to a BT node is at best ignored and at worst a dropped packet, so the
     * builder refuses and the backend never writes. */
    {
        Uint8 out[64];

        CHECK(SDLOP_PS_OutputInitForBus(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, out, sizeof(out)) == 6,
              "a USB DS4 must still get its init report");
        CHECK(SDLOP_PS_OutputInitForBus(SDLOP_PS_DS5, SDLOP_PS_BUS_USB, out, sizeof(out)) == 49,
              "a USB DS5 must still get its init report");
        CHECK(SDLOP_PS_OutputInitForBus(SDLOP_PS_DS4, SDLOP_PS_BUS_BLUETOOTH, out, sizeof(out)) == 0,
              "a Bluetooth DS4 must NOT be sent the USB init report");
        CHECK(SDLOP_PS_OutputInitForBus(SDLOP_PS_DS5, SDLOP_PS_BUS_BLUETOOTH, out, sizeof(out)) == 0,
              "a Bluetooth DS5 must NOT be sent the USB init report");
    }

    /* ---- 11. rumble output reports ------------------------------------- *
     *
     * Every one of these fields matters: the DS4 ignores rumble entirely
     * unless the effect mask at [1] has bit 0x01 set, so a report with the
     * right bytes and the wrong mask is a silently dead motor. */
    {
        Uint8 out[80];
        int n;

        /* DS4 USB: report 0x05, 32 bytes, mask 0x01, right [4], left [5]. */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildRumble(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, 0x8000, 0xFFFF, out, sizeof(out));
        CHECK(n == 32, "the DS4 rumble report is 32 bytes, got %d", n);
        CHECK(out[0] == 0x05, "the DS4 rumble report id must be 0x05, got %02x", out[0]);
        CHECK(out[1] == 0x01, "the DS4 rumble mask must be 0x01, got %02x", out[1]);
        CHECK(out[4] == 255, "high rumble 0xffff must scale to 255 at [4], got %u", out[4]);
        CHECK(out[5] == 128, "low rumble 0x8000 must scale to 128 at [5], got %u", out[5]);
        CHECK(out[2] == 0 && out[3] == 0, "unused DS4 effect bytes must be zeroed");
        CHECK(out[6] == 0 && out[7] == 0 && out[8] == 0,
              "rumble must not touch the DS4 LED bytes");

        /* A zero-rumble report is still a valid stop: mask kept, values 0. */
        n = SDLOP_PS_BuildRumble(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, 0, 0, out, sizeof(out));
        CHECK(n == 32 && out[1] == 0x01 && out[4] == 0 && out[5] == 0,
              "a stop must keep the DS4 rumble mask, else the pad ignores it");

        /* DS5 USB: report 0x02, 48 bytes, effects base 1, right [3], left [4]. */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildRumble(SDLOP_PS_DS5, SDLOP_PS_BUS_USB, 0x4000, 0xC000, out, sizeof(out));
        CHECK(n == 48, "the DS5 rumble report is 48 bytes, got %d", n);
        CHECK(out[0] == 0x02, "the DS5 rumble report id must be 0x02, got %02x", out[0]);
        CHECK(out[1] == 0x00 && out[2] == 0x00,
              "rumble alone must set neither DS5 enable byte, got %02x %02x", out[1], out[2]);
        CHECK(out[3] == 192, "high rumble 0xc000 must scale to 192 at [3], got %u", out[3]);
        CHECK(out[4] == 64, "low rumble 0x4000 must scale to 64 at [4], got %u", out[4]);
        CHECK(out[44] == 0 && out[45] == 0 && out[46] == 0,
              "rumble must not touch the DS5 lightbar");

        /* Bluetooth no longer refuses: it produces its own 78-byte packet
         * (checked in section 13). What it must never do is emit the USB
         * layout, so assert the shape rather than a zero return. */
        {
            int bt = SDLOP_PS_BuildRumble(SDLOP_PS_DS4, SDLOP_PS_BUS_BLUETOOTH, 0xFFFF, 0xFFFF, out, sizeof(out));
            CHECK(bt == 78 && out[0] == 0x11,
                  "Bluetooth DS4 rumble must be a 78-byte report 0x11, got %d bytes / id %02x", bt, out[0]);
        }
        /* A bus that is neither USB nor Bluetooth is still refused. */
        CHECK(SDLOP_PS_BuildRumble(SDLOP_PS_DS4, 0x0001, 0xFFFF, 0xFFFF, out, sizeof(out)) == 0,
              "an unknown bus must still be refused");

        /* Buffers too small, unknown model, null buffer. */
        CHECK(SDLOP_PS_BuildRumble(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, 1, 1, out, 31) == 0,
              "a 31-byte buffer must be refused for the 32-byte DS4 report");
        CHECK(SDLOP_PS_BuildRumble(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, 1, 1, out, 32) == 32,
              "a 32-byte buffer must be accepted for the DS4 report");
        CHECK(SDLOP_PS_BuildRumble(SDLOP_PS_DS5, SDLOP_PS_BUS_USB, 1, 1, out, 47) == 0,
              "a 47-byte buffer must be refused for the 48-byte DS5 report");
        CHECK(SDLOP_PS_BuildRumble(SDLOP_PS_NONE, SDLOP_PS_BUS_USB, 1, 1, out, sizeof(out)) == 0,
              "an unknown model must produce no rumble report");
        CHECK(SDLOP_PS_BuildRumble(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, 1, 1, NULL, 64) == 0,
              "a null buffer must be refused");
    }

    /* ---- 12. lightbar output reports ----------------------------------- */
    {
        Uint8 out[80];
        int n;

        /* DS4: mask 0x02, colour at [6..8]. */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildLED(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, 0x12, 0x34, 0x56, out, sizeof(out));
        CHECK(n == 32, "the DS4 LED report is 32 bytes, got %d", n);
        CHECK(out[0] == 0x05, "the DS4 LED report id must be 0x05, got %02x", out[0]);
        CHECK(out[1] == 0x02, "the DS4 LED mask must be 0x02, got %02x", out[1]);
        CHECK(out[4] == 0 && out[5] == 0, "setting the LED must not spin the DS4 motors");
        CHECK(out[6] == 0x12 && out[7] == 0x34 && out[8] == 0x56,
              "the DS4 colour must land at [6..8], got %02x %02x %02x", out[6], out[7], out[8]);

        /* DS5: effects base 1, lightbar enabled by bit 0x10 of enable bits 2,
         * colour at [1+44 .. 1+46] = [45..47]. */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildLED(SDLOP_PS_DS5, SDLOP_PS_BUS_USB, 0x12, 0x34, 0x56, out, sizeof(out));
        CHECK(n == 48, "the DS5 LED report is 48 bytes, got %d", n);
        CHECK(out[0] == 0x02, "the DS5 LED report id must be 0x02, got %02x", out[0]);
        CHECK(out[2] == 0x10,
              "the DS5 lightbar enable (0x10) must be at [2], got %02x -- without it the pad ignores the colour",
              out[2]);
        CHECK(out[3] == 0 && out[4] == 0, "setting the DS5 LED must not spin the motors");
        CHECK(out[45] == 0x12 && out[46] == 0x34 && out[47] == 0x56,
              "the DS5 colour must land at [45..47], got %02x %02x %02x", out[45], out[46], out[47]);

        /* The DS5 brightness/anim bytes are zeroed (brightness 0 would mean
         * "dark" if it were an active field; SDL leaves it 0 and relies on the
         * enable bit, so a nonzero brightness would be the surprising case). */
        CHECK(out[43] == 0, "the DS5 LED brightness byte must be left at 0, got %u", out[43]);

        /* Bluetooth LEDs are supported now (section 13); the USB layout must
         * still never appear on a Bluetooth bus. */
        {
            int bt = SDLOP_PS_BuildLED(SDLOP_PS_DS4, SDLOP_PS_BUS_BLUETOOTH, 1, 2, 3, out, sizeof(out));
            CHECK(bt == 78 && out[0] == 0x11,
                  "Bluetooth DS4 LED must be a 78-byte report 0x11, got %d bytes / id %02x", bt, out[0]);
        }
        CHECK(SDLOP_PS_BuildLED(SDLOP_PS_DS4, 0x0001, 1, 2, 3, out, sizeof(out)) == 0,
              "an unknown bus must still be refused");
        CHECK(SDLOP_PS_BuildLED(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, 1, 2, 3, out, 31) == 0,
              "a buffer too small for the DS4 LED report must be refused");
        CHECK(SDLOP_PS_BuildLED(SDLOP_PS_NONE, SDLOP_PS_BUS_USB, 1, 2, 3, out, sizeof(out)) == 0,
              "an unknown model must produce no LED report");
    }

    /* ---- 13. Bluetooth effect reports --------------------------------- *
     *
     * Until now Bluetooth rumble and LED were refused outright, which meant a
     * BT pad got no feedback at all. The layouts differ from USB in two ways
     * that are easy to get wrong: a 78-byte packet with a CRC-32 at [74], and
     * the effects struct moved to 6 (DS4) or 3 (DS5) from 4 and 1.
     *
     * The CRC is checked against an independently computed value rather than
     * against the implementation: crc32(0xA2 + first 74 bytes), little-endian.
     * Checking a CRC with the same code that produced it proves nothing.
     */
    {
        Uint8 out[128];
        int n;

        /* --- DS4 --- */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildRumble(SDLOP_PS_DS4, SDLOP_PS_BUS_BLUETOOTH,
                                 0xFFFF, 0xFFFF, out, sizeof(out));
        CHECK(n == 78, "the Bluetooth DS4 rumble report is 78 bytes, got %d", n);
        CHECK(out[0] == 0x11, "the Bluetooth DS4 report id must be 0x11, got %02x", out[0]);
        CHECK((out[1] & 0xC0) == 0xC0,
              "the Bluetooth DS4 header must carry the HID+CRC magic 0xC0, got %02x", out[1]);
        CHECK((out[1] & 0x3F) == 4,
              "the Bluetooth DS4 header must carry the 4 ms report interval, got %02x", out[1]);
        CHECK(out[3] == 0x01,
              "the Bluetooth DS4 rumble mask must be 0x01, got %02x -- without it the pad ignores the motors", out[3]);
        CHECK(out[6] == 255 && out[7] == 255,
              "the Bluetooth DS4 rumble must land at [6] and [7], got %u %u", out[6], out[7]);
        CHECK(out[8] == 0 && out[9] == 0 && out[10] == 0,
              "rumble must not touch the Bluetooth DS4 LED bytes");
        CHECK(out[78] == 0xAA, "the report must not run past 78 bytes");

        /* --- DS5 --- */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildRumble(SDLOP_PS_DS5, SDLOP_PS_BUS_BLUETOOTH,
                                 0x8000, 0x0000, out, sizeof(out));
        CHECK(n == 78, "the Bluetooth DS5 rumble report is 78 bytes, got %d", n);
        CHECK(out[0] == 0x31, "the Bluetooth DS5 report id must be 0x31, got %02x", out[0]);
        CHECK(out[1] == 0x00 && out[2] == 0x10,
              "the Bluetooth DS5 header must be 00 10, got %02x %02x", out[1], out[2]);
        /* The struct starts at 3, and inside it enable bits 1 is offset 0,
         * bits 2 offset 1, rumble right offset 2 and left offset 3 -- so the
         * absolute bytes are [3], [4], [5], [6]. */
        CHECK(out[3] == 0, "DS5 rumble alone must not set enable bits 1, got %02x", out[3]);
        CHECK(out[4] == 0, "DS5 rumble alone must not set enable bits 2, got %02x", out[4]);
        /* SDL maps low_frequency -> rumble_left and high_frequency ->
         * rumble_right (SDL_hidapi_ps4.c:896). This call passed low=0x8000,
         * high=0, so the LEFT motor must move and the right must not. */
        CHECK(out[5] == 0 && out[6] == 128,
              "low_frequency must drive the left motor at [6], got right=[5]=%u left=[6]=%u",
              out[5], out[6]);

        /* --- custom ctrl value baked in --- */
        SDL_memset(out, 0, sizeof(out));
        SDLOP_PS_AppendBluetoothCRC(SDLOP_PS_DS4, out, 74, sizeof(out));
        CHECK(out[74] == 0xa9 && out[75] == 0x90 && out[76] == 0xaa && out[77] == 0x0e,
              "crc32 over 0xA2 + 74 zero bytes must be 0eaa90a9 little-endian, got %02x%02x%02x%02x",
              out[77], out[76], out[75], out[74]);

    }

    /* ---- 14. SDL_SendGamepadEffect: raw effect structs ------------------ *
     *
     * SDL copies the caller's effects struct to the transport's offset and
     * changes nothing else. That matters because the DualSense's adaptive
     * trigger fields (rgucRightTriggerEffect at 10, rgucLeftTriggerEffect at
     * 21) are only reachable this way -- SDL has no API for them and no SDL
     * driver ever writes them.
     *
     * So: the struct must arrive intact, at the right offset, for both
     * models and both transports, and the surrounding header must be what the
     * pad expects.
     */
    {
        Uint8 effect[64];
        Uint8 out[128];
        int n;

        /* A DS5 effects struct as an application would fill it in: enable
         * bits 2 = 0x04|0x10, rumble right/left, and a right-trigger effect. */
        SDL_memset(effect, 0, sizeof(effect));
        effect[1] = 0x14;   /* ucEnableBits2 */
        effect[2] = 0x22;   /* ucRumbleRight */
        effect[3] = 0x33;   /* ucRumbleLeft */
        effect[10] = 0xA1;  /* rgucRightTriggerEffect[0] */
        effect[11] = 0xA2;
        effect[21] = 0xB1;  /* rgucLeftTriggerEffect[0] */
        effect[46] = 0xFF;  /* ucLedBlue */

        /* --- DS5 over USB: struct at 1, report 0x02, 48 bytes --- */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildEffect(SDLOP_PS_DS5, SDLOP_PS_BUS_USB, effect, 47, out, sizeof(out));
        CHECK(n == 48, "the DS5 USB effect report is 48 bytes, got %d", n);
        CHECK(out[0] == 0x02, "the DS5 USB effect report id must be 0x02, got %02x", out[0]);
        CHECK(out[1 + 1] == 0x14, "the DS5 enable bits must land at [2], got %02x", out[1 + 1]);
        CHECK(out[1 + 2] == 0x22 && out[1 + 3] == 0x33,
              "DS5 rumble must stay at struct offsets 2 and 3, got %02x %02x", out[1 + 2], out[1 + 3]);
        CHECK(out[1 + 10] == 0xA1 && out[1 + 11] == 0xA2,
              "the right trigger effect must survive verbatim at struct offset 10 -- this is the only "
              "route to adaptive triggers, got %02x %02x", out[1 + 10], out[1 + 11]);
        CHECK(out[1 + 21] == 0xB1, "the left trigger effect must survive at struct offset 21, got %02x",
              out[1 + 21]);
        CHECK(out[1 + 46] == 0xFF, "the LED byte must survive at struct offset 46, got %02x", out[1 + 46]);

        /* --- DS5 over Bluetooth: struct at 3, report 0x31, 78 bytes, CRC --- */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildEffect(SDLOP_PS_DS5, SDLOP_PS_BUS_BLUETOOTH, effect, 47, out, sizeof(out));
        CHECK(n == 78, "the DS5 Bluetooth effect report is 78 bytes, got %d", n);
        CHECK(out[0] == 0x31, "the DS5 Bluetooth effect report id must be 0x31, got %02x", out[0]);
        CHECK(out[3 + 10] == 0xA1,
              "the right trigger effect must be at [13] over Bluetooth, got %02x", out[3 + 10]);
        CHECK(out[78] == 0xAA, "the report must not run past 78 bytes");

        /* --- DS4 over USB: struct at 4 --- */
        SDL_memset(effect, 0, sizeof(effect));
        effect[0] = 0x11; /* ucRumbleRight */
        effect[1] = 0x22; /* ucRumbleLeft */
        effect[2] = 0x33; /* ucLedRed */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildEffect(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, effect, 9, out, sizeof(out));
        CHECK(n == 32, "the DS4 USB effect report is 32 bytes, got %d", n);
        CHECK(out[0] == 0x05, "the DS4 USB effect report id must be 0x05, got %02x", out[0]);
        CHECK(out[4] == 0x11 && out[5] == 0x22 && out[6] == 0x33,
              "the DS4 struct must land at 4, got %02x %02x %02x", out[4], out[5], out[6]);

        /* --- DS4 over Bluetooth: struct at 6 --- */
        SDL_memset(out, 0xAA, sizeof(out));
        n = SDLOP_PS_BuildEffect(SDLOP_PS_DS4, SDLOP_PS_BUS_BLUETOOTH, effect, 9, out, sizeof(out));
        CHECK(n == 78, "the DS4 Bluetooth effect report is 78 bytes, got %d", n);
        CHECK(out[0] == 0x11, "the DS4 Bluetooth effect report id must be 0x11, got %02x", out[0]);
        CHECK(out[6] == 0x11 && out[7] == 0x22 && out[8] == 0x33,
              "the DS4 struct must land at 6 over Bluetooth, got %02x %02x %02x",
              out[6], out[7], out[8]);

        /* --- truncation and refusal ---
         *
         * SDL truncates an oversized struct to what fits rather than failing;
         * copying beyond the report would corrupt the CRC. */
        CHECK(SDLOP_PS_BuildEffect(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, effect, 200, out, sizeof(out)) == 32,
              "an oversized effect struct must be truncated to the report, not rejected");
        CHECK(SDLOP_PS_BuildEffect(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, effect, 9, out, 31) == 0,
              "a buffer too small for the report must be refused");
        CHECK(SDLOP_PS_BuildEffect(SDLOP_PS_DS4, SDLOP_PS_BUS_USB, NULL, 9, out, sizeof(out)) == 0,
              "a null effect must be refused");
        CHECK(SDLOP_PS_BuildEffect(SDLOP_PS_DS5, SDLOP_PS_BUS_USB, effect, 0, out, sizeof(out)) == 0,
              "a zero-size effect must be refused");
        CHECK(SDLOP_PS_BuildEffect(SDLOP_PS_DS5, 0x0002, effect, 9, out, sizeof(out)) == 0,
              "an unknown bus must be refused");
    }

    /* ---- 15. DualSense Edge -------------------------------------------- *
     *
     * The Edge shares the DualSense report layout and adds two paddles in the
     * last two bits of the third button byte. That byte is also where a plain
     * DualSense puts its function buttons, so the bits mean different things
     * depending on the model -- reading them as paddles on a non-Edge pad
     * would invent two buttons that do not exist.
     */
    {
        Uint8 edge[128];
        int esize;
        SDLop_PS_State est;

        CHECK(SDLOP_PS_Identify(0x054c, 0x0df2) == SDLOP_PS_DS5_EDGE,
              "the DualSense Edge (0x0df2) must be identified");
        CHECK(SDLOP_PS_Identify(0x054c, 0x0ce6) == SDLOP_PS_DS5,
              "a plain DualSense must stay a DS5, not become an Edge");

        /* Both models must still get their output reports: an Edge that could
         * not be switched to enhanced mode or have its lightbar set would be
         * a silent regression. */
        {
            Uint8 out[128];
            CHECK(SDLOP_PS_OutputInit(SDLOP_PS_DS5_EDGE, out, sizeof(out)) == 49,
                  "the Edge must get the DS5 init report");
            CHECK(SDLOP_PS_OutputInitForBus(SDLOP_PS_DS5_EDGE, SDLOP_PS_BUS_USB, out, sizeof(out)) == 49,
                  "the Edge must get the DS5 init report over USB");
            CHECK(SDLOP_PS_BuildRumble(SDLOP_PS_DS5_EDGE, SDLOP_PS_BUS_USB, 1, 1, out, sizeof(out)) == 48,
                  "the Edge must accept the DS5 rumble report");
            CHECK(SDLOP_PS_BuildRumble(SDLOP_PS_DS5_EDGE, SDLOP_PS_BUS_BLUETOOTH, 1, 1, out, sizeof(out)) == 78,
                  "the Edge must accept the DS5 Bluetooth rumble report");
            CHECK(SDLOP_PS_BuildLED(SDLOP_PS_DS5_EDGE, SDLOP_PS_BUS_USB, 1, 2, 3, out, sizeof(out)) == 48,
                  "the Edge must accept the DS5 LED report");
            CHECK(SDLOP_PS_BuildEffect(SDLOP_PS_DS5_EDGE, SDLOP_PS_BUS_USB, edge, 10, out, sizeof(out)) == 48,
                  "the Edge must accept an effects struct");
        }

        /* Paddles set: the last two bits of button byte 2. */
        build_ds5(edge, &esize, false, 0x80, 0x80, 0x80, 0x80, 0, 0, 0x08, 0x00, 0xC0,
                  0, 0, 0, 0, 0, 0);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5_EDGE, edge, esize, &est),
              "an Edge report must parse");
        CHECK(est.buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE1],
              "bit 0x40 of the third button byte must be the left paddle on an Edge");
        CHECK(est.buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1],
              "bit 0x80 of the third button byte must be the right paddle on an Edge");

        /* Same bytes, plain DualSense: those must NOT become paddles. */
        build_ds5(edge, &esize, false, 0x80, 0x80, 0x80, 0x80, 0, 0, 0x08, 0x00, 0xC0,
                  0, 0, 0, 0, 0, 0);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5, edge, esize, &est),
              "the same report must parse on a plain DualSense");
        CHECK(!est.buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE1],
              "a plain DualSense must not report a left paddle from the function-button bit");
        CHECK(!est.buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1],
              "a plain DualSense must not report a right paddle from the function-button bit");

        /* The Fn buttons are the *other* two bits, and they are the part of
         * this mapping that is inferred from SDL's header rather than read off
         * a capture -- so pin them separately. A swap between the Fn bits and
         * the primary paddles is the most likely way to get this wrong. */
        build_ds5(edge, &esize, false, 0x80, 0x80, 0x80, 0x80, 0, 0, 0x08, 0x00, 0x30,
                  0, 0, 0, 0, 0, 0);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5_EDGE, edge, esize, &est),
              "an Edge report with only the Fn bits set must parse");
        CHECK(est.buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE2],
              "bit 0x10 must be LEFT_PADDLE2 (the left Fn button)");
        CHECK(est.buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2],
              "bit 0x20 must be RIGHT_PADDLE2 (the right Fn button)");
        CHECK(!est.buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE1] &&
              !est.buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1],
              "the Fn bits must not also set the primary paddles");

        /* And the Edge over Bluetooth shifts by one like everything else. */
        build_ds5(edge, &esize, true, 0x80, 0x80, 0x80, 0x80, 0, 0, 0x08, 0x00, 0xC0,
                  0, 0, 0, 0, 0, 0);
        CHECK(SDLOP_PS_ParseReport(SDLOP_PS_DS5_EDGE, edge, esize, &est),
              "an Edge Bluetooth report must parse");
        CHECK(est.buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE1] &&
              est.buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1],
              "the Edge paddles must decode over Bluetooth too");
        CHECK(est.axes[0] == 128,
              "the Edge Bluetooth stick must still come from the payload at 2, got %d", est.axes[0]);
    }

    if (failures == 0) {
        printf("test_hidraw_ps: all checks passed\n");
        return 0;
    }
    printf("test_hidraw_ps: %d check(s) failed\n", failures);
    return 1;
}
