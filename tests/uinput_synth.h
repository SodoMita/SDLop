/*
  Tiny synthetic evdev device via /dev/uinput, for tests and latency
  benchmarks. Not part of the library.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#ifndef uinput_synth_h_
#define uinput_synth_h_

#include <stdbool.h>
#include <stdint.h>

typedef struct UInputDevice UInputDevice;

/* Returns NULL when /dev/uinput is unavailable (test should skip). */
UInputDevice *uinput_synth_create(const char *name);
/* Joystick with the given absolute axes and joystick-range buttons. */
UInputDevice *uinput_synth_create_joystick(const char *name,
                                           const uint16_t *axes, int num_axes,
                                           const uint16_t *buttons, int num_buttons);
/* Same, optionally tagged INPUT_PROP_ACCELEROMETER, which is what makes
   ABS_X/Y/Z a motion sensor rather than the left stick. */
UInputDevice *uinput_synth_create_joystick_props(const char *name,
                                                 const uint16_t *axes, int num_axes,
                                                 const uint16_t *buttons, int num_buttons,
                                                 bool accelerometer);
/* Same, with absinfo.resolution set to `resolution` on every axis -- what a
   real sensor node reports (hid-playstation: DS_ACC_RES_PER_G = 8192). */
UInputDevice *uinput_synth_create_joystick_res(const char *name,
                                               const uint16_t *axes, int num_axes,
                                               const uint16_t *buttons, int num_buttons,
                                               bool accelerometer, int32_t resolution);
/* Same, with force-feedback effects advertised. `ff_rumble` gives FF_RUMBLE
   (two motors), `ff_sine` also FF_SINE (the fallback SDL accepts). */
UInputDevice *uinput_synth_create_joystick_full(const char *name,
                                                const uint16_t *axes, int num_axes,
                                                const uint16_t *buttons, int num_buttons,
                                                bool accelerometer, bool ff_rumble,
                                                bool ff_sine);
/* Accelerometer/gyroscope-style evdev sensor (INPUT_PROP_ACCELEROMETER +
   ABS_X/Y/Z, no keys/relative axes). NULL when /dev/uinput is unavailable. */
UInputDevice *uinput_synth_create_sensor(const char *name, bool gyro);
/* True when this kernel can emulate FF through uinput (UI_GET_VERSION > 0 and
   EVIOCGEFFECTS > 0 on a probe device). When false, no FF effect can be
   uploaded by anyone, so an FF test must skip rather than report a failure. */
bool uinput_synth_ff_supported(void);

void uinput_synth_destroy(UInputDevice *dev);

/* True only when the complete native record was written. EINTR retries;
 * backpressure waits are bounded. On failure false is returned with errno. */
bool uinput_synth_key(UInputDevice *dev, uint16_t code, int32_t value);
bool uinput_synth_abs(UInputDevice *dev, uint16_t code, int32_t value);
bool uinput_synth_rel(UInputDevice *dev, uint16_t code, int32_t value);
bool uinput_synth_syn(UInputDevice *dev);

#endif /* uinput_synth_h_ */
