/*
  SDLop - hidraw report parsing for Sony DualShock 4 / DualSense.

  This file contains no I/O and no SDL state: it turns one HID input report into
  a neutral description of what it carried. That split is deliberate. A hidraw
  device cannot be synthesised by /dev/uinput (uinput only creates evdev nodes),
  and uhid -- which can -- is absent from some kernels and containers, so the
  only part of a hidraw backend that can be checked without hardware is the
  parsing. Keeping it pure means the parsers can be tested against reports
  built from known offsets, which is what tests/test_hidraw_ps.c does.

  The report layouts, bit masks, 12-bit touchpad packing and scaling factors
  below are taken from SDL3's own drivers -- src/joystick/hidapi/SDL_hidapi_ps4.c
  and SDL_hidapi_ps5.c -- not guessed. Where SDL applies a calibration read
  from the device at open time, this uses the documented fallback values, which
  is exactly what SDL itself uses when that read fails.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_hidraw_ps.h"

#include <string.h>

/* Sony's USB vendor id. */
#define SDLOP_USB_VENDOR_SONY 0x054c

/* DS4 report ids: 0x01 over USB, 0x11 over Bluetooth. */
#define PS4_REPORT_ID_USB 0x01
#define PS4_REPORT_ID_BT  0x11

/* DS5: 0x31 is the enhanced report, the only one with IMU and touchpad. */
/* 0x01 is the USB state report; 0x31 is the Bluetooth one. */
#define PS5_REPORT_ID_USB_STATE 0x01
#define PS5_REPORT_ID_ENHANCED 0x31

int SDLOP_PS_Identify(Uint16 vendor, Uint16 product)
{
    if (vendor != SDLOP_USB_VENDOR_SONY) {
        return SDLOP_PS_NONE;
    }
    switch (product) {
    case 0x05c4: /* DualShock 4 */
    case 0x09cc: /* DualShock 4, later revision */
    case 0x0ba0: /* DualShock 4 USB wireless adapter */
        return SDLOP_PS_DS4;
    case 0x0ce6: /* DualSense */
        return SDLOP_PS_DS5;
    case 0x0df2: /* DualSense Edge: same reports, plus two paddles */
        return SDLOP_PS_DS5_EDGE;
    default:
        return SDLOP_PS_NONE;
    }
}

/* The reports carry little-endian 16-bit IMU samples. */
static Sint16 load16(const Uint8 *p)
{
    return (Sint16)(Uint16)((Uint16)p[0] | ((Uint16)p[1] << 8));
}

/* SDL scales an 8-bit stick or trigger byte to the signed full range. */
static Sint16 u8_to_axis(Uint8 v)
{
    return (Sint16)(((int)v * 257) - 32768);
}

/*
  Sony's hat encoding is not SDL's: 0 is up, the values run clockwise, and 8 is
  centred. SDL maps it with a switch rather than arithmetic, and so does this --
  the low nibble does not decompose into independent north/east bits.
*/
static Uint8 ps_hat_to_sdl(Uint8 ps_hat)
{
    switch (ps_hat & 0x0f) {
    case 0: return SDL_HAT_UP;
    case 1: return SDL_HAT_RIGHTUP;
    case 2: return SDL_HAT_RIGHT;
    case 3: return SDL_HAT_RIGHTDOWN;
    case 4: return SDL_HAT_DOWN;
    case 5: return SDL_HAT_LEFTDOWN;
    case 6: return SDL_HAT_LEFT;
    case 7: return SDL_HAT_LEFTUP;
    default: return SDL_HAT_CENTERED;
    }
}

/*
  One finger is packed into four bytes: a counter/flag byte whose high bit is
  clear while the finger is down, then 12 bits of X and 12 bits of Y:
      x = data[0] | ((data[1] & 0x0f) << 8)
      y = (data[1] >> 4) | (data[2] << 4)
*/
static void parse_touch(const Uint8 *p, float scale_x, float scale_y, SDLop_PS_Touch *out)
{
    int raw_x, raw_y;

    out->down = ((p[0] & 0x80) == 0);
    raw_x = p[1] | (((int)p[2] & 0x0f) << 8);
    raw_y = (p[2] >> 4) | ((int)p[3] << 4);
    out->x = (float)raw_x * scale_x;
    out->y = (float)raw_y * scale_y;
}

/* ------------------------------------------------------------------------- */
/* DualShock 4                                                                */
/* ------------------------------------------------------------------------- */

/*
  DS4 enhanced report, offsets into the payload after the report id
  (SDL_hidapi_ps4.c, PS4StatePacket_t):

    0..3    left X, left Y, right X, right Y
    4..6    buttons / hat / counter
    7,8     left trigger, right trigger
    9,10    timestamp
    13..18  gyro X/Y/Z   (int16 LE)
    19..24  accel X/Y/Z  (int16 LE)
    30      battery
    33      touch 1 counter, 34..36 touch 1 data
    37      touch 2 counter, 38..40 touch 2 data
*/
#define PS4_OFF_AXES     0
#define PS4_OFF_BUTTONS  4
#define PS4_OFF_TRIGGERS 7
#define PS4_OFF_GYRO     13
#define PS4_OFF_ACCEL    19
#define PS4_OFF_TOUCH1   33
#define PS4_OFF_TOUCH2   37

/* SDL_hidapi_ps4.c uses 1/1920 by 1/920 of the physical touchpad. */
#define PS4_TOUCHPAD_SCALE_X (5.20833333e-4f)
#define PS4_TOUCHPAD_SCALE_Y (1.08695652e-3f)

/* SDL's fallback when the device's calibration cannot be read. */
#define PS4_GYRO_UNITS_PER_DEG (16.0f)
#define PS4_ACCEL_UNITS_PER_G  (8192.0f)

static bool parse_ds4(const Uint8 *report, int size, SDLop_PS_State *out, int start)
{
    /* `start` is where the PS4StatePacket_t begins: 1 after the report id for
     * USB and for the 10-byte "simple" reports, but 3 over Bluetooth, where
     * SDL's own driver notes "Bluetooth state packets have two additional
     * bytes at the beginning" and parses from data[3]. Using 1 for both -- as
     * an earlier version of this did -- reads every Bluetooth field two bytes
     * early: sticks from the padding, buttons from the axes, IMU from whatever
     * precedes it. Nothing crashes; the values are simply wrong, which is the
     * worst way for this to fail. */
    const Uint8 *p = report;
    int payload = size - start;

    /* Refuse a report that cannot carry the axes. Reporting six axes decoded
     * from bytes that are not there would look like a working controller
     * sending nonsense rather than like a report this parser should not have
     * accepted. */
    /* Require the whole state packet this function claims to decode, offsets
     * 0..24: sticks, buttons, hat, triggers and the IMU. A shorter report is
     * refused rather than decoded from whatever happens to follow it. The
     * 10-byte "simple" report a pad sends before enhanced mode has no IMU, so
     * treating it as this packet would report fabricated sensor values. */
    if (payload < PS4_OFF_ACCEL + 6) {
        return false;
    }

    out->num_axes = 6;
    out->axes[0] = u8_to_axis(p[start + PS4_OFF_AXES + 0]);
    out->axes[1] = u8_to_axis(p[start + PS4_OFF_AXES + 1]);
    out->axes[2] = u8_to_axis(p[start + PS4_OFF_AXES + 2]);
    out->axes[3] = u8_to_axis(p[start + PS4_OFF_AXES + 3]);
    out->axes[4] = u8_to_axis(p[start + PS4_OFF_TRIGGERS + 0]);
    out->axes[5] = u8_to_axis(p[start + PS4_OFF_TRIGGERS + 1]);

    {
        Uint8 b0 = p[start + PS4_OFF_BUTTONS + 0];
        Uint8 b1 = p[start + PS4_OFF_BUTTONS + 1];
        Uint8 b2 = p[start + PS4_OFF_BUTTONS + 2];
        Uint8 face = (Uint8)(b0 >> 4);

        /* Face buttons in the high nibble, hat in the low nibble. */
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

        /* Some arcade sticks set only the digital trigger bits and leave the
         * analog value at zero; SDL promotes a set bit to full throttle. */
        if ((b1 & 0x04) && out->axes[4] == -32768) {
            out->axes[4] = 32767;
        }
        if ((b1 & 0x08) && out->axes[5] == -32768) {
            out->axes[5] = 32767;
        }

        out->hat = ps_hat_to_sdl(b0 & 0x0f);
    }

    if (payload >= PS4_OFF_ACCEL + 6) {
        out->has_gyro = true;
        out->gyro[0] = ((float)load16(p + start + PS4_OFF_GYRO + 0) / PS4_GYRO_UNITS_PER_DEG) * (SDL_PI_F / 180.0f);
        out->gyro[1] = ((float)load16(p + start + PS4_OFF_GYRO + 2) / PS4_GYRO_UNITS_PER_DEG) * (SDL_PI_F / 180.0f);
        out->gyro[2] = ((float)load16(p + start + PS4_OFF_GYRO + 4) / PS4_GYRO_UNITS_PER_DEG) * (SDL_PI_F / 180.0f);
        out->has_accel = true;
        out->accel[0] = ((float)load16(p + start + PS4_OFF_ACCEL + 0) / PS4_ACCEL_UNITS_PER_G) * SDL_STANDARD_GRAVITY;
        out->accel[1] = ((float)load16(p + start + PS4_OFF_ACCEL + 2) / PS4_ACCEL_UNITS_PER_G) * SDL_STANDARD_GRAVITY;
        out->accel[2] = ((float)load16(p + start + PS4_OFF_ACCEL + 4) / PS4_ACCEL_UNITS_PER_G) * SDL_STANDARD_GRAVITY;
    }

    if (payload >= PS4_OFF_TOUCH2 + 4) {
        out->has_touchpad = true;
        out->num_touch_fingers = 2;
        parse_touch(p + start + PS4_OFF_TOUCH1, PS4_TOUCHPAD_SCALE_X, PS4_TOUCHPAD_SCALE_Y, &out->touch[0]);
        parse_touch(p + start + PS4_OFF_TOUCH2, PS4_TOUCHPAD_SCALE_X, PS4_TOUCHPAD_SCALE_Y, &out->touch[1]);
    }
    return true;
}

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

static bool parse_ds5(int model, const Uint8 *report, int size, SDLop_PS_State *out, int start)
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

/* ------------------------------------------------------------------------- */
/* Output reports: rumble and lightbar                                        */
/* ------------------------------------------------------------------------- */

/*
  Layouts are SDL's (SDL_hidapi_ps4.c / SDL_hidapi_ps5.c). The masks matter: a
  pad ignores a field whose effect bit is not set, so sending rumble without
  the mask changes nothing at all -- a failure that looks like a dead motor.

  DS4 USB, report 0x05, 32 bytes:
      0      report id 0x05
      1      effect mask: 0x01 rumble, 0x02 LED
      4      DS4EffectsState_t: rumble right, rumble left, LED r, g, b, ...

  DS5 USB, report 0x02, 48 bytes:
      0      report id 0x02
      1      DS5EffectsState_t: enable bits 1, enable bits 2, rumble right,
             rumble left, ... enable bits 2 bit 0x01 = right trigger effect,
             0x02 = left trigger effect, 0x04 = both, 0x10 = lightbar
*/
#define SDL_BUS_USB SDLOP_PS_BUS_USB

static Uint8 u16_to_u8(Uint16 v)
{
    /* SDL stores rumble as 16 bits and the pad takes 8. */
    return (Uint8)(v >> 8);
}

/* CRC-32 as hidp/Bluetooth expects it: the HIDP header byte 0xA2 is part of
 * the computation (SDL_hidapi_ps4.c does exactly this). */
static Uint32 hidp_crc32(Uint32 crc, const Uint8 *data, size_t len)
{
    static Uint32 table[256];
    static bool table_ready;

    if (!table_ready) {
        for (Uint32 i = 0; i < 256; ++i) {
            Uint32 c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        table_ready = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    }
    return ~crc;
}

int SDLOP_PS_AppendBluetoothCRC(int model, Uint8 *buffer, int size, int buflen)
{
    Uint8 header = 0xA2;
    Uint32 crc;

    (void)model;
    if (!buffer || size <= 0 || size + 4 > buflen) {
        return 0;
    }
    crc = hidp_crc32(0, &header, 1);
    crc = hidp_crc32(crc, buffer, (size_t)size);
    memcpy(buffer + size, &crc, sizeof(crc));
    return size + (int)sizeof(crc);
}

/*
  Bluetooth effect reports, both 78 bytes with a CRC-32 at [74].

  DS4 (SDL_hidapi_ps4.c, HIDAPI_DriverPS4_InternalSendJoystickEffect):
      0      report id 0x11 (k_EPS4ReportIdBluetoothEffects)
      1      0xC0 | report interval -- "magic value HID + CRC". Without the
             0x80 bit the pad ignores the CRC and drops the packet; without
             0x40 it ignores the report body entirely.
      2      zero
      3      effect mask: 0x01 rumble, 0x02 LED
      4,5    zero
      6      DS4EffectsState_t starts here (rumble right, left, LED r, g, b)
     74      CRC-32 over 0xA2 + bytes 0..73

  DS5 (SDL_hidapi_ps5.c):
      0      report id 0x31 (k_EPS5ReportIdBluetoothEffects)
      1      0x00 tag/sequence
      2      0x10 magic value
      3      DS5EffectsState_t starts here
     74      CRC-32 over 0xA2 + bytes 0..73

  The DS4's Bluetooth effects struct sits at 6 while its USB one sits at 4,
  and the DS5's sits at 3 against USB's 1. Those shifts are the whole reason
  these are separate builders.
*/
#define BT_EFFECT_REPORT_SIZE 78
#define BT_EFFECT_CRC_OFFSET  74
#define BT_EFFECT_BODY_SIZE   BT_EFFECT_CRC_OFFSET /* bytes covered by the CRC */

/* Put a report id and header on a 78-byte buffer and zero it, returning the
 * offset the effects struct goes at. */
static int bt_effect_begin(int model, Uint8 *buffer, int buflen)
{
    if (!buffer || buflen < BT_EFFECT_REPORT_SIZE) {
        return -1;
    }
    memset(buffer, 0, BT_EFFECT_REPORT_SIZE);

    switch (model) {
    case SDLOP_PS_DS4:
        buffer[0] = 0x11;                 /* k_EPS4ReportIdBluetoothEffects */
        buffer[1] = (Uint8)(0xC0 | 0x04); /* HID + CRC | report interval 4 ms */
        return 6;
    case SDLOP_PS_DS5:
    case SDLOP_PS_DS5_EDGE:
        buffer[0] = 0x31;                 /* k_EPS5ReportIdBluetoothEffects */
        buffer[1] = 0x00;                 /* tag and sequence */
        buffer[2] = 0x10;                 /* magic value */
        return 3;
    default:
        return -1;
    }
}

static int bt_effect_finish(int model, Uint8 *buffer)
{
    /* The CRC covers the first 74 bytes; the last 4 hold it. */
    return SDLOP_PS_AppendBluetoothCRC(model, buffer, BT_EFFECT_BODY_SIZE,
                                       BT_EFFECT_REPORT_SIZE);
}

static int build_bt_rumble(int model, Uint16 low, Uint16 high, Uint8 *buffer, int buflen)
{
    int base = bt_effect_begin(model, buffer, buflen);

    if (base < 0) {
        return 0;
    }
    if (model == SDLOP_PS_DS4) {
        /* The mask at [3] is what makes the pad look at the rumble bytes at
         * all; without it the values are silently ignored. DS4EffectsState_t
         * also starts with the two motor bytes. */
        buffer[3] = 0x01; /* k_EPS4EffectRumble */
        buffer[base + 0] = u16_to_u8(high); /* ucRumbleRight */
        buffer[base + 1] = u16_to_u8(low);  /* ucRumbleLeft */
    } else {
        /* DS5EffectsState_t starts with two enable bytes, so its motors are at
         * struct offsets 2 and 3 -- not 0 and 1 as on the DS4. Using the DS4
         * offsets here wrote rumble into the enable bits, which set the
         * lightbar flag and left the motors at zero. */
        buffer[base + 2] = u16_to_u8(high); /* ucRumbleRight */
        buffer[base + 3] = u16_to_u8(low);  /* ucRumbleLeft */
    }
    return bt_effect_finish(model, buffer);
}

static int build_bt_led(int model, Uint8 r, Uint8 g, Uint8 b, Uint8 *buffer, int buflen)
{
    int base = bt_effect_begin(model, buffer, buflen);

    if (base < 0) {
        return 0;
    }
    if (model == SDLOP_PS_DS4) {
        buffer[3] = 0x02; /* k_EPS4EffectLED */
        buffer[base + 2] = r;
        buffer[base + 3] = g;
        buffer[base + 4] = b;
    } else {
        /* DS5: lightbar is enable bit 0x10 of the second enable byte, and the
         * colour is at struct offsets 44..46. */
        buffer[base + 1] = 0x10; /* ucEnableBits2 */
        buffer[base + 44] = r;
        buffer[base + 45] = g;
        buffer[base + 46] = b;
    }
    return bt_effect_finish(model, buffer);
}

/*
  SDL_SendGamepadEffect(): a raw backend effects struct, placed at the same
  offsets SDL itself uses (HIDAPI_DriverPS5_InternalSendJoystickEffect copies
  `effect` to data[offset] and nothing else).

  This is the only route to adaptive trigger effects, because SDL has no API
  for them: DS5EffectsState_t has rgucRightTriggerEffect[11] at 10 and
  rgucLeftTriggerEffect[11] at 21, but no SDL driver ever writes those fields.
  An application that fills in a DS5 effects struct itself can therefore set
  them through SDL_SendGamepadEffect, and this function must not get in the
  way -- it copies the caller's bytes verbatim.

  Note what is deliberately NOT done here: ucEnableBits2 bits 0x01/0x02
  ("right/left trigger effect") are not set on the caller's behalf. Those bits
  enable *trigger rumble* on the DS5, not the adaptive effects, and SDL does
  not set them either. Setting them would switch on behaviour the caller did
  not ask for.
*/
int SDLOP_PS_BuildEffect(int model, Uint16 bus, const void *effect, int size,
                         Uint8 *buffer, int buflen)
{
    int offset;
    int report_size;
    int copy;

    if (!buffer || !effect || size <= 0) {
        return 0;
    }
    if (model != SDLOP_PS_DS4 && !SDLOP_PS_IS_DS5(model)) {
        return 0;
    }

    if (bus == SDLOP_PS_BUS_BLUETOOTH) {
        /* Both effect reports are 78 bytes, and bt_effect_begin() is the one
         * place that knows where each model's struct goes on Bluetooth (6 on
         * the DS4, 3 on the DS5). It returns that offset; there is no second
         * copy of the number here to drift out of step with it. */
        report_size = BT_EFFECT_REPORT_SIZE;
        offset = bt_effect_begin(model, buffer, buflen);
    } else if (bus == SDLOP_PS_BUS_USB) {
        /* USB: 32 bytes with the struct at 4 on the DS4, 48 with it at 1 on
         * the DS5. */
        report_size = (model == SDLOP_PS_DS4) ? 32 : 48;
        offset = (model == SDLOP_PS_DS4) ? 4 : 1;
        if (buflen >= report_size) {
            memset(buffer, 0, (size_t)report_size);
            buffer[0] = (model == SDLOP_PS_DS4) ? 0x05 : 0x02;
        }
    } else {
        return 0; /* not a transport this backend knows */
    }

    if (offset < 0 || buflen < report_size) {
        return 0;
    }

    /* Verbatim, truncated to what fits -- exactly SDL's own copying rule. */
    copy = size;
    if (copy > report_size - offset) {
        copy = report_size - offset;
    }
    memcpy(buffer + offset, effect, (size_t)copy);

    if (bus == SDLOP_PS_BUS_BLUETOOTH) {
        return bt_effect_finish(model, buffer);
    }
    return report_size;
}

int SDLOP_PS_BuildRumble(int model, Uint16 bus, Uint16 low, Uint16 high, Uint8 *buffer, int buflen)
{
    if (!buffer) {
        return 0;
    }
    if (bus == SDLOP_PS_BUS_BLUETOOTH) {
        return build_bt_rumble(model, low, high, buffer, buflen);
    }
    if (bus != SDL_BUS_USB) {
        return 0; /* not a transport this backend knows */
    }

    switch (model) {
    case SDLOP_PS_DS4: {
        if (buflen < 32) {
            return 0;
        }
        memset(buffer, 0, 32);
        buffer[0] = 0x05;               /* k_EPS4ReportIdUsbEffects */
        buffer[1] = 0x01;               /* k_EPS4EffectRumble */
        buffer[4] = u16_to_u8(high);    /* ucRumbleRight */
        buffer[5] = u16_to_u8(low);     /* ucRumbleLeft */
        return 32;
    }
    case SDLOP_PS_DS5:
    case SDLOP_PS_DS5_EDGE: {
        if (buflen < 48) {
            return 0;
        }
        memset(buffer, 0, 48);
        buffer[0] = 0x02;               /* k_EPS5ReportIdUsbEffects */
        buffer[1] = 0x00;               /* ucEnableBits1: no special effects */
        buffer[2] = 0x00;               /* ucEnableBits2: no lightbar change */
        buffer[3] = u16_to_u8(high);    /* ucRumbleRight */
        buffer[4] = u16_to_u8(low);     /* ucRumbleLeft */
        return 48;
    }
    default:
        return 0;
    }
}

int SDLOP_PS_BuildLED(int model, Uint16 bus, Uint8 r, Uint8 g, Uint8 b, Uint8 *buffer, int buflen)
{
    if (!buffer) {
        return 0;
    }
    if (bus == SDLOP_PS_BUS_BLUETOOTH) {
        return build_bt_led(model, r, g, b, buffer, buflen);
    }
    if (bus != SDL_BUS_USB) {
        return 0;
    }

    switch (model) {
    case SDLOP_PS_DS4: {
        if (buflen < 32) {
            return 0;
        }
        memset(buffer, 0, 32);
        buffer[0] = 0x05;
        buffer[1] = 0x02;               /* k_EPS4EffectLED */
        buffer[6] = r;                  /* ucLedRed */
        buffer[7] = g;                  /* ucLedGreen */
        buffer[8] = b;                  /* ucLedBlue */
        return 32;
    }
    case SDLOP_PS_DS5:
    case SDLOP_PS_DS5_EDGE: {
        /* The DS5 effects struct starts at offset 1, so DS5EffectsState_t
         * offset N lives at buffer[1 + N]. The colour is at 44..46 and the
         * lightbar is enabled by bit 0x10 of enable bits 2. */
        const int base = 1;
        if (buflen < 48) {
            return 0;
        }
        memset(buffer, 0, 48);
        buffer[0] = 0x02;                       /* k_EPS5ReportIdUsbEffects */
        buffer[base + 0] = 0x00;                /* ucEnableBits1 */
        buffer[base + 1] = 0x10;                /* ucEnableBits2: lightbar */
        buffer[base + 41] = 0x00;               /* ucLedAnim */
        buffer[base + 42] = 0x00;               /* ucLedBrightness */
        buffer[base + 44] = r;                  /* ucLedRed */
        buffer[base + 45] = g;                  /* ucLedGreen */
        buffer[base + 46] = b;                  /* ucLedBlue */
        return 48;
    }
    default:
        return 0;
    }
}

