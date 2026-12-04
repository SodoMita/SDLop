/*
  SDLop - hidraw report parsing for Sony DualShock 4 / DualSense (declarations).

  See sdlop_hidraw_ps.c for why this is pure and separate from the backend.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#ifndef SDLOP_HIDRAW_PS_H
#define SDLOP_HIDRAW_PS_H

#include <SDL3/SDL.h>
#include <SDL3/SDL_gamepad.h>

/* Models SDLOP_PS_Identify() can return. */
#define SDLOP_PS_NONE 0
#define SDLOP_PS_DS4  1
#define SDLOP_PS_DS5  2

/* One finger on the touchpad. */
typedef struct SDLop_PS_Touch
{
    bool down;
    float x, y;
} SDLop_PS_Touch;

/* Everything one input report says. Fields the report did not carry are left
 * false/zero, so the caller can tell "no IMU in this report" from "IMU reads
 * zero". */
typedef struct SDLop_PS_State
{
    int num_axes;
    Sint16 axes[6];      /* LX, LY, RX, RY, LT, RT, already in SDL's range */
    bool buttons[SDL_GAMEPAD_BUTTON_COUNT];
    Uint8 hat;           /* SDL_HAT_* */

    bool has_gyro;
    float gyro[3];       /* rad/s */
    bool has_accel;
    float accel[3];      /* m/s^2 */

    bool has_touchpad;
    int num_touch_fingers;
    SDLop_PS_Touch touch[2];
} SDLop_PS_State;

/* Which driver (if any) handles this vendor/product. */
int SDLOP_PS_Identify(Uint16 vendor, Uint16 product);

/* Decode one input report. `report[0]` is the HID report id. Returns false if
 * the report is not a state report this model understands, in which case `out`
 * is left zeroed. */
bool SDLOP_PS_ParseReport(int model, const Uint8 *report, int size, SDLop_PS_State *out);

/* Build the output report that switches the pad into enhanced mode. Returns
 * the number of bytes written, or 0 if the model has no such report. */
int SDLOP_PS_OutputInit(int model, Uint8 *buffer, int buflen);

#endif /* SDLOP_HIDRAW_PS_H */
