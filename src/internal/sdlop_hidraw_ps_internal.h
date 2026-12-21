/* SDLop - shared DualShock/DualSense parsing helpers across the split
 * TUs (sdlop_hidraw_ps.c, sdlop_hidraw_ps5.c, sdlop_hidraw_ps_out.c). */
#ifndef sdlop_hidraw_ps_internal_h_
#define sdlop_hidraw_ps_internal_h_

#include "internal/sdlop_hidraw_ps.h"

#include <string.h>

#define SDLOP_USB_VENDOR_SONY 0x054c

/* DS4 report ids: 0x01 over USB, 0x11 over Bluetooth. */
#define PS4_REPORT_ID_USB 0x01
#define PS4_REPORT_ID_BT  0x11

/* DS5: 0x31 is the enhanced report, the only one with IMU and touchpad. */
/* 0x01 is the USB state report; 0x31 is the Bluetooth one. */
#define PS5_REPORT_ID_USB_STATE 0x01
#define PS5_REPORT_ID_ENHANCED 0x31

Sint16 load16(const Uint8 *p);
Sint16 u8_to_axis(Uint8 v);
Uint8 ps_hat_to_sdl(Uint8 ps_hat);
void parse_touch(const Uint8 *p, float scale_x, float scale_y, SDLop_PS_Touch *out);
bool parse_ds4(const Uint8 *report, int size, SDLop_PS_State *out, int start);

#endif /* sdlop_hidraw_ps_internal_h_ */
