/* SDLop - DualSense (PS5) report parsing and output init. Split
   from sdlop_hidraw_ps.c at its section banners. */
#include "internal/sdlop_hidraw_ps_internal.h"

/* ------------------------------------------------------------------------- */
/* DualSense                                                                  */
/* ------------------------------------------------------------------------- */

/*
  DS5, offsets into the payload after the report id (SDL_hidapi_ps5.c,
  PS5StatePacket_t). The two transports differ by one byte: 0x01 is the USB
  state report with the payload at data[1], 0x31 is the Bluetooth one with an
  extra leading byte so the payload is at data[2]. parse_ds5() takes the start
  as a parameter for that reason, the same way parse_ds4() does.

    0..3    left X, left Y, right X, right Y
    4,5     left trigger, right trigger
    6       counter
    7..10   buttons / hat, 4 bytes
    11..14  packet sequence
    15..20  gyro X/Y/Z   (int16 LE)
    21..26  accel X/Y/Z  (int16 LE)
    27..30  sensor timestamp
    31      sensor temperature
    32      touch 1 counter, 33..35 touch 1 data
    36      touch 2 counter, 37..39 touch 2 data
*/
#define PS5_OFF_AXES     0
#define PS5_OFF_TRIGGERS 4
#define PS5_OFF_BUTTONS  7
#define PS5_OFF_GYRO     15
#define PS5_OFF_ACCEL    21
#define PS5_OFF_TOUCH1   32
#define PS5_OFF_TOUCH2   36

/* SDL_hidapi_ps5.c: 1/1920 by 1/1070. The Y scale differs from the DS4's. */
#define PS5_TOUCHPAD_SCALE_X (5.20833333e-4f)
#define PS5_TOUCHPAD_SCALE_Y (9.34579439e-4f)

/* SDL_hidapi_ps5.c: 1024 units per degree/s, 8192 units per g. */
#define PS5_GYRO_UNITS_PER_DEG (1024.0f)
#define PS5_ACCEL_UNITS_PER_G  (8192.0f)

bool parse_ds5(int model, const Uint8 *report, int size, SDLop_PS_State *out, int start)
{
    const Uint8 *p = report;
    int payload = size - start;

    /* Same rule as the DS4: a report that cannot carry the axes is refused
     * rather than decoded into plausible-looking zeros. */
    /* The whole 0x31 packet including the IMU: offsets 0..26. */
    if (payload < PS5_OFF_ACCEL + 6) {
        return false;
    }

    out->num_axes = 6;
    out->axes[0] = u8_to_axis(p[start + PS5_OFF_AXES + 0]);
    out->axes[1] = u8_to_axis(p[start + PS5_OFF_AXES + 1]);
    out->axes[2] = u8_to_axis(p[start + PS5_OFF_AXES + 2]);
    out->axes[3] = u8_to_axis(p[start + PS5_OFF_AXES + 3]);
    out->axes[4] = u8_to_axis(p[start + PS5_OFF_TRIGGERS + 0]);
    out->axes[5] = u8_to_axis(p[start + PS5_OFF_TRIGGERS + 1]);

    {
        Uint8 b0 = p[start + PS5_OFF_BUTTONS + 0];
        Uint8 b1 = p[start + PS5_OFF_BUTTONS + 1];
        Uint8 b2 = p[start + PS5_OFF_BUTTONS + 2];
        Uint8 face = (Uint8)(b0 >> 4);

        out->buttons[SDL_GAMEPAD_BUTTON_WEST] = (face & 0x01) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_SOUTH] = (face & 0x02) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_EAST] = (face & 0x04) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_NORTH] = (face & 0x08) != 0;

        out->buttons[SDL_GAMEPAD_BUTTON_LEFT_SHOULDER] = (b1 & 0x01) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER] = (b1 & 0x02) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_BACK] = (b1 & 0x10) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_START] = (b1 & 0x20) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_LEFT_STICK] = (b1 & 0x40) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_RIGHT_STICK] = (b1 & 0x80) != 0;

        out->buttons[SDL_GAMEPAD_BUTTON_GUIDE] = (b2 & 0x01) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_TOUCHPAD] = (b2 & 0x02) != 0;
        out->buttons[SDL_GAMEPAD_BUTTON_MISC1] = (b2 & 0x04) != 0; /* microphone */

        /* The top four bits of this byte are paddles, but only on an Edge.
         *
         *   bit 0x40 -> LEFT_PADDLE1   (primary/upper)
         *   bit 0x80 -> RIGHT_PADDLE1  (primary/upper)
         *   bit 0x10 -> LEFT_PADDLE2   (the "left Fn" button)
         *   bit 0x20 -> RIGHT_PADDLE2  (the "right Fn" button)
         *
         * The Fn pairing is SDL's own: include/SDL3/SDL_gamepad.h describes
         * RIGHT_PADDLE2 as the Edge's "right Fn button" and LEFT_PADDLE2 as its
         * "left Fn button", which leaves the other two bits as the primary
         * paddles. That assignment is inferred from the header rather than read
         * off a capture.
         *
         * Gated on the model on purpose. SDL's driver sends these bits for every
         * DualSense and relies on a non-Edge pad having too few buttons for them
         * to be stored; doing the same here would depend on that count staying
         * right elsewhere, so this says it explicitly instead. */
        if (model == SDLOP_PS_DS5_EDGE) {
            out->buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE1] = (b2 & 0x40) != 0;
            out->buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1] = (b2 & 0x80) != 0;
            out->buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE2] = (b2 & 0x10) != 0;
            out->buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2] = (b2 & 0x20) != 0;
        }
        /* Digital trigger fallback, as on the DS4. */
        if ((b1 & 0x04) && p[start + PS5_OFF_TRIGGERS + 0] == 0) {
            out->axes[4] = 32767;
        }
        if ((b1 & 0x08) && p[start + PS5_OFF_TRIGGERS + 1] == 0) {
            out->axes[5] = 32767;
        }

        out->hat = ps_hat_to_sdl(b0 & 0x0f);
    }

    if (payload >= PS5_OFF_ACCEL + 6) {
        out->has_gyro = true;
        out->gyro[0] = ((float)load16(p + start + PS5_OFF_GYRO + 0) / PS5_GYRO_UNITS_PER_DEG) * (SDL_PI_F / 180.0f);
        out->gyro[1] = ((float)load16(p + start + PS5_OFF_GYRO + 2) / PS5_GYRO_UNITS_PER_DEG) * (SDL_PI_F / 180.0f);
        out->gyro[2] = ((float)load16(p + start + PS5_OFF_GYRO + 4) / PS5_GYRO_UNITS_PER_DEG) * (SDL_PI_F / 180.0f);
        out->has_accel = true;
        out->accel[0] = ((float)load16(p + start + PS5_OFF_ACCEL + 0) / PS5_ACCEL_UNITS_PER_G) * SDL_STANDARD_GRAVITY;
        out->accel[1] = ((float)load16(p + start + PS5_OFF_ACCEL + 2) / PS5_ACCEL_UNITS_PER_G) * SDL_STANDARD_GRAVITY;
        out->accel[2] = ((float)load16(p + start + PS5_OFF_ACCEL + 4) / PS5_ACCEL_UNITS_PER_G) * SDL_STANDARD_GRAVITY;
    }

    if (payload >= PS5_OFF_TOUCH2 + 4) {
        out->has_touchpad = true;
        out->num_touch_fingers = 2;
        parse_touch(p + start + PS5_OFF_TOUCH1, PS5_TOUCHPAD_SCALE_X, PS5_TOUCHPAD_SCALE_Y, &out->touch[0]);
        parse_touch(p + start + PS5_OFF_TOUCH2, PS5_TOUCHPAD_SCALE_X, PS5_TOUCHPAD_SCALE_Y, &out->touch[1]);
    }
    return true;
}

bool SDLOP_PS_ParseReport(int model, const Uint8 *report, int size, SDLop_PS_State *out)
{
    if (!report || !out || size < 1) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->hat = SDL_HAT_CENTERED;

    switch (model) {
    case SDLOP_PS_DS4:
        /* 0x01 over USB, 0x11 over Bluetooth. Anything else is not a state
         * report -- 0x05 is the calibration feature report, for instance.
         *
         * The sizes are SDL's (HIDAPI_DriverPS4_IsPacketValid), and they are
         * not decoration: a DS4 sends a 10-byte report 0x01 when it is in
         * simple mode, and a USB-dongle report 0x01 is only a live state
         * packet when byte 31 says a pad is connected. Accepting any length
         * would let a short or simple packet through and read its invented
         * tail as gyro, accelerometer and touchpad values. */
        if (report[0] == PS4_REPORT_ID_BT) {
            /* Bluetooth state packets are 78 bytes with two additional leading
             * bytes, the first of which (bit 0x80) notes that HID data is
             * present. */
            if (size < 78 || !(report[1] & 0x80)) {
                return false;
            }
            return parse_ds4(report, size, out, 3);
        }
        if (report[0] == PS4_REPORT_ID_USB) {
            /* 64 bytes is the enhanced report; 10 is the simple one, which
             * carries sticks and buttons but no IMU or touchpad, and is refused
             * here rather than reported as a full packet. */
            if (size < 64) {
                return false;
            }
            if (report[31] & 0x04) {
                /* The dongle sets this bit when no pad is behind it. */
                return false;
            }
            return parse_ds4(report, size, out, 1);
        }
        return false;

    case SDLOP_PS_DS5:
    case SDLOP_PS_DS5_EDGE:
        /* In SDL (HIDAPI_DriverPS5_UpdateDevice), 0x01 is the USB state
         * report, whose payload starts right after the id, and 0x31 is the
         * *Bluetooth* report, which carries one extra leading byte so its
         * payload starts at offset 2. Reading 0x31 as if the payload started at
         * 1 would shift every axis, button and IMU sample by one byte -- the
         * same failure the DS4 had, and just as convincing to look at. */
        if (report[0] == PS5_REPORT_ID_USB_STATE) {
            return parse_ds5(model, report, size, out, 1);
        }
        if (report[0] == PS5_REPORT_ID_ENHANCED) {
            if (size < 78) {
                /* Bluetooth packets are 78 bytes and CRC-checked by SDL; a
                 * short one is not a state packet. */
                return false;
            }
            return parse_ds5(model, report, size, out, 2);
        }
        return false;

    default:
        return false;
    }
}

int SDLOP_PS_OutputInit(int model, Uint8 *buffer, int buflen)
{
    if (!buffer) {
        return 0;
    }
    switch (model) {
    case SDLOP_PS_DS4:
        /* SDL_hidapi_ps4.c: { 0x05, 0xFF, 0x00, 0x00, 0x00, 0x00 } switches
         * the pad to enhanced reports. */
        if (buflen < 6) {
            return 0;
        }
        buffer[0] = 0x05;
        buffer[1] = 0xFF;
        buffer[2] = 0x00;
        buffer[3] = 0x00;
        buffer[4] = 0x00;
        buffer[5] = 0x00;
        return 6;

    case SDLOP_PS_DS5:
    case SDLOP_PS_DS5_EDGE:
        /* SDL_hidapi_ps5.c sends { 0x02, flags } where 0x01 requests effects
         * and 0x02 requests haptics; 0x03 asks for both. SDL pads it to the
         * report size, which is what the zero fill is for. */
        if (buflen < 49) {
            return 0;
        }
        memset(buffer, 0, 49);
        buffer[0] = 0x02;
        buffer[1] = 0x03;
        return 49;

    default:
        return 0;
    }
}

int SDLOP_PS_OutputInitForBus(int model, Uint16 bus, Uint8 *buffer, int buflen)
{
    /* See the header: a Bluetooth pad is never sent the USB init report. */
    if (bus != SDLOP_PS_BUS_USB) {
        return 0;
    }
    return SDLOP_PS_OutputInit(model, buffer, buflen);
}
