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
/* The HID_ID bus values (linux/input.h BUS_USB / BUS_BLUETOOTH). */
#define SDLOP_PS_BUS_USB 0x03
#define SDLOP_PS_BUS_BLUETOOTH 0x05

/* Models SDLOP_PS_Identify() can return. DS5_EDGE is a DualSense variant: it
 * shares the DS5 report layout and adds two paddle buttons in the last two bits
 * of the third button byte. */
#define SDLOP_PS_NONE    0
#define SDLOP_PS_DS4     1
#define SDLOP_PS_DS5     2
#define SDLOP_PS_DS5_EDGE 3

/* True for the models that speak the DualSense report layout (DS5 and Edge). */
#define SDLOP_PS_IS_DS5(model) ((model) == SDLOP_PS_DS5 || (model) == SDLOP_PS_DS5_EDGE)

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

/* The same, for a pad reached over `bus`.
 *
 * On USB a DS4 needs report 0x05 to be told to send enhanced reports. On
 * Bluetooth it does not: SDL's PS4 driver reads the first report and only asks
 * for enhanced mode when the pad is still sending simple reports, and the USB
 * effect report is not a valid Bluetooth packet in any case. So this returns 0
 * for Bluetooth rather than writing a USB report into a BT node. */
int SDLOP_PS_OutputInitForBus(int model, Uint16 bus, Uint8 *buffer, int buflen);

/* Build a rumble output report for `bus`. `low`/`high` are the 16-bit SDL
 * rumble values (SDL scales them to the pad's 8 bits). Returns bytes written,
 * or 0 for a model or bus this does not handle.
 *
 * USB: DS4 report 0x05 / 32 bytes with the effects struct at 4; DS5 report
 * 0x02 / 48 bytes with it at 1.
 * Bluetooth: both are 78 bytes with a CRC-32 at [74], but the struct sits at 6
 * on the DS4 and 3 on the DS5, and the DS4 needs its effect mask at [3] or it
 * ignores the rumble bytes entirely. Returns 0 if `buflen` cannot hold the
 * report. */
int SDLOP_PS_BuildRumble(int model, Uint16 bus, Uint16 low, Uint16 high, Uint8 *buffer, int buflen);

/* LED (lightbar) output report, same rules as the rumble builder: 32/48 bytes
 * over USB, 78 with a CRC over Bluetooth. */
int SDLOP_PS_BuildLED(int model, Uint16 bus, Uint8 r, Uint8 g, Uint8 b, Uint8 *buffer, int buflen);

/* Build the output report SDL_SendGamepadEffect() implies: `effect` is a raw
 * backend effects struct (DS4EffectsState_t or DS5EffectsState_t) and is copied
 * verbatim at the offset that struct sits at on this transport -- 4 or 6 on the
 * DS4, 1 or 3 on the DS5. Returns the report size, or 0.
 *
 * This is how adaptive trigger effects are reachable at all: SDL has no API for
 * them, and no SDL driver ever fills in the DS5's trigger effect fields, so the
 * only way an application can set them is to send the struct itself. The
 * enable bits are the caller's to set, not this function's. */
int SDLOP_PS_BuildEffect(int model, Uint16 bus, const void *effect, int size,
                         Uint8 *buffer, int buflen);

/* hid-playstation accepts Bluetooth output reports only with a CRC32 appended,
 * computed over the 0xA2 HIDP header followed by the report. Returns the new
 * size, or 0 if it does not fit. */
int SDLOP_PS_AppendBluetoothCRC(int model, Uint8 *buffer, int size, int buflen);

/* ---- Connection layer: discovery ---------------------------------------- */

/* One hidraw node that belongs to a pad this backend can parse. */
typedef struct SDLop_HID_Device
{
    char node[32];       /* "hidraw0" -- sysfs name, no /dev prefix */
    char name[128];      /* HID_NAME */
    char phys[128];      /* HID_PHYS: identifies the physical pad */
    char uniq[64];       /* HID_UNIQ: MAC address on Bluetooth, empty on USB */
    Uint16 bus;          /* 0x03 USB, 0x05 Bluetooth */
    Uint16 vendor;
    Uint16 product;
    int model;           /* SDLOP_PS_DS4 / SDLOP_PS_DS5 */
} SDLop_HID_Device;

/* Parse one /sys/class/hidraw/hidrawN/device/uevent file. Returns false when
 * the text does not describe a Sony pad this backend handles. */
bool SDLOP_HID_ParseUevent(const char *text, SDLop_HID_Device *out);

/* Scan `sysfs_root` (normally "/sys/class/hidraw") for such nodes. `sysfs_root`
 * is a parameter rather than a constant so the scan can be tested against a
 * fake tree. A missing directory is not an error. */
bool SDLOP_HID_Enumerate(const char *sysfs_root, SDLop_HID_Device *out, int max_out, int *count);

/* How many distinct physical pads those nodes represent. A DS4 exposes several
 * hidraw nodes that share one HID_PHYS. */
int SDLOP_HID_CountDistinctPads(const SDLop_HID_Device *devs, int count);

#endif /* SDLOP_HIDRAW_PS_H */
