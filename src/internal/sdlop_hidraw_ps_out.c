/* SDLop - DualShock/DualSense output reports (rumble, lightbar,
   Bluetooth CRC). Split from sdlop_hidraw_ps.c at its banners. */
#include "internal/sdlop_hidraw_ps_internal.h"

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

Uint8 u16_to_u8(Uint16 v)
{
    /* SDL stores rumble as 16 bits and the pad takes 8. */
    return (Uint8)(v >> 8);
}

/* CRC-32 as hidp/Bluetooth expects it: the HIDP header byte 0xA2 is part of
 * the computation (SDL_hidapi_ps4.c does exactly this). */
Uint32 hidp_crc32(Uint32 crc, const Uint8 *data, size_t len)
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
int bt_effect_begin(int model, Uint8 *buffer, int buflen)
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

int bt_effect_finish(int model, Uint8 *buffer)
{
    /* The CRC covers the first 74 bytes; the last 4 hold it. */
    return SDLOP_PS_AppendBluetoothCRC(model, buffer, BT_EFFECT_BODY_SIZE,
                                       BT_EFFECT_REPORT_SIZE);
}

int build_bt_rumble(int model, Uint16 low, Uint16 high, Uint8 *buffer, int buflen)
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

int build_bt_led(int model, Uint8 r, Uint8 g, Uint8 b, Uint8 *buffer, int buflen)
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
