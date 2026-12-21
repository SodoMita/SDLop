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

#include "internal/sdlop_hidraw_ps_internal.h"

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
Sint16 load16(const Uint8 *p)
{
    return (Sint16)(Uint16)((Uint16)p[0] | ((Uint16)p[1] << 8));
}

/* SDL scales an 8-bit stick or trigger byte to the signed full range. */
Sint16 u8_to_axis(Uint8 v)
{
    return (Sint16)(((int)v * 257) - 32768);
}

/*
  Sony's hat encoding is not SDL's: 0 is up, the values run clockwise, and 8 is
  centred. SDL maps it with a switch rather than arithmetic, and so does this --
  the low nibble does not decompose into independent north/east bits.
*/
Uint8 ps_hat_to_sdl(Uint8 ps_hat)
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
void parse_touch(const Uint8 *p, float scale_x, float scale_y, SDLop_PS_Touch *out)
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

bool parse_ds4(const Uint8 *report, int size, SDLop_PS_State *out, int start)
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
