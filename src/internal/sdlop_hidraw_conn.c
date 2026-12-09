/*
  SDLop - hidraw device enumeration for Sony DualShock 4 / DualSense (#22).

  This is the connection layer's discovery half: find candidate /dev/hidraw*
  nodes and work out which Sony model each one is. Like sdlop_hidraw_ps.c it
  keeps the interesting part free of hard-coded system paths and of any state,
  so it can be driven from a fake sysfs tree in a test -- which matters because
  this environment has no hidraw devices and no uhid to make one with.

  Where the attributes come from
  ------------------------------
  /sys/class/hidraw/hidrawN/device/uevent holds exactly the fields needed, and
  the parsing here follows SDL's own Linux HID backend
  (src/hidapi/linux/hid.c, parse_hid_vid_pid_from_uevent):

      HID_ID=0003:0000054C:000005C4
             |     |         +-- product id
             |     +------------ vendor id
             +------------------ bus type: 0003 USB, 0005 Bluetooth

  HID_PHYS and HID_UNIQ identify the *physical* device. Two hidraw nodes that
  share a HID_PHYS belong to the same pad (a DS4 exposes a separate node per
  report type), and the evdev node for the same pad is found by matching the
  vendor/product plus the bus.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_hidraw_ps.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>

#define SDLOP_HID_BUS_USB 0x03
#define SDLOP_HID_BUS_BT  0x05

/* Parse the uevent file of one hidraw node. Returns false when the file does
 * not describe a device this backend wants. */
bool SDLOP_HID_ParseUevent(const char *text, SDLop_HID_Device *out)
{
    const char *line;
    bool have_id = false;

    if (!text || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    line = text;
    while (*line) {
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);

        if (len > 7 && strncmp(line, "HID_ID=", 7) == 0) {
            unsigned int bus = 0, vendor = 0, product = 0;
            /* HID_ID=0003:0000054C:000005C4 -- all three fields are hex and
             * the vendor/product are zero padded. */
            if (sscanf(line + 7, "%x:%x:%x", &bus, &vendor, &product) == 3) {
                out->bus = (Uint16)bus;
                out->vendor = (Uint16)vendor;
                out->product = (Uint16)product;
                have_id = true;
            }
        } else if (len > 9 && strncmp(line, "HID_NAME=", 9) == 0) {
            size_t n = len - 9;
            if (n >= sizeof(out->name)) {
                n = sizeof(out->name) - 1;
            }
            memcpy(out->name, line + 9, n);
            out->name[n] = '\0';
        } else if (len > 9 && strncmp(line, "HID_PHYS=", 9) == 0) {
            size_t n = len - 9;
            if (n >= sizeof(out->phys)) {
                n = sizeof(out->phys) - 1;
            }
            memcpy(out->phys, line + 9, n);
            out->phys[n] = '\0';
        } else if (len > 9 && strncmp(line, "HID_UNIQ=", 9) == 0) {
            size_t n = len - 9;
            if (n >= sizeof(out->uniq)) {
                n = sizeof(out->uniq) - 1;
            }
            memcpy(out->uniq, line + 9, n);
            out->uniq[n] = '\0';
        }

        if (!eol) {
            break;
        }
        line = eol + 1;
    }

    if (!have_id) {
        return false;
    }
    /* Only the models this backend can parse are interesting. A Sony pad of an
     * unknown model is deliberately not claimed: pretending to drive it and
     * sending it a report it does not understand is worse than leaving it to
     * evdev. */
    out->model = SDLOP_PS_Identify(out->vendor, out->product);
    return out->model != SDLOP_PS_NONE;
}

/* Real sysfs path for one node. */
static void uevent_path(const char *sysfs_root, const char *node, char *buf, size_t buflen)
{
    SDL_snprintf(buf, buflen, "%s/%s/device/uevent", sysfs_root, node);
}

bool SDLOP_HID_Enumerate(const char *sysfs_root, SDLop_HID_Device *out, int max_out, int *count)
{
    DIR *dir;
    struct dirent *ent;
    int n = 0;

    if (count) {
        *count = 0;
    }
    if (!sysfs_root || !out || max_out <= 0) {
        return false;
    }

    dir = opendir(sysfs_root);
    if (!dir) {
        /* No /sys/class/hidraw is a normal state -- no HID devices, or a
         * kernel without the class -- and must not be an error for the
         * joystick subsystem. */
        return true;
    }

    while ((ent = readdir(dir)) != NULL) {
        char path[512];
        char text[2048];
        FILE *f;
        size_t got;

        if (n >= max_out) {
            break;
        }
        if (strncmp(ent->d_name, "hidraw", 6) != 0) {
            continue;
        }

        uevent_path(sysfs_root, ent->d_name, path, sizeof(path));
        f = fopen(path, "r");
        if (!f) {
            continue; /* node went away between readdir and open */
        }
        got = fread(text, 1, sizeof(text) - 1, f);
        fclose(f);
        text[got] = '\0';

        if (SDLOP_HID_ParseUevent(text, &out[n])) {
            SDL_snprintf(out[n].node, sizeof(out[n].node), "hidraw%s",
                         ent->d_name + 6);
            ++n;
        }
    }
    closedir(dir);

    if (count) {
        *count = n;
    }
    return true;
}

int SDLOP_HID_CountDistinctPads(const SDLop_HID_Device *devs, int count)
{
    int distinct = 0;

    for (int i = 0; i < count; ++i) {
        bool seen = false;
        for (int j = 0; j < i; ++j) {
            /* Two nodes describing the same physical device share HID_PHYS.
             * Without HID_PHYS (should not happen, but is not fatal) fall back
             * to treating every node as its own pad rather than merging
             * unrelated controllers. */
            if (devs[i].phys[0] && strcmp(devs[i].phys, devs[j].phys) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            ++distinct;
        }
    }
    return distinct;
}
