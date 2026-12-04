/*
  SDLop test: hidraw discovery (#22).

  The hidraw backend's report decoding is covered by test_hidraw_ps. This covers
  the other testable half: reading /sys/class/hidraw/hidrawN/device/uevent and
  deciding which nodes belong to a pad this backend can drive.

  It runs against a sysfs tree the test builds itself in a temporary directory,
  which is the only way to exercise this here: the environment has no hidraw
  devices, and uhid -- which could create one -- is absent from the kernel. The
  real path is a parameter of SDLOP_HID_Enumerate() for exactly this reason.

  What is asserted:

    - HID_ID is parsed in the 0003:0000054C:000005C4 form SDL's Linux HID
      backend documents, into bus/vendor/product
    - a DS4 on USB and a DualSense on Bluetooth are both recognised, with the
      right model
    - a real product id that this backend does not drive is refused rather than
      claimed -- pretending to drive an unknown Sony pad and sending it a report
      it does not understand is worse than leaving it to evdev
    - a non-Sony device is refused
    - a uevent with no HID_ID, or with a malformed one, is refused
    - HID_NAME/HID_PHYS/HID_UNIQ are captured, including truncation safety
    - several nodes sharing one HID_PHYS count as ONE pad (a DS4 exposes a node
      per report type)
    - nodes with different HID_PHYS count as separate pads
    - a missing sysfs directory is not an error
    - enumeration stops at max_out instead of overrunning the caller's array

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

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

/* ---- helpers to build a fake sysfs tree -------------------------------- */

static void make_tree_root(char *dir, size_t len)
{
    SDL_snprintf(dir, len, "/tmp/sdlop_hidraw_test_%d", (int)SDL_GetTicks());
    SDL_CreateDirectory(dir);
}

static void add_node(const char *root, const char *node, const char *uevent)
{
    char device_dir[512];
    char path[600];
    FILE *f;

    SDL_snprintf(device_dir, sizeof(device_dir), "%s/%s/device", root, node);
    SDL_CreateDirectory(device_dir);

    SDL_snprintf(path, sizeof(path), "%s/%s/device/uevent", root, node);
    f = fopen(path, "w");
    if (f) {
        fwrite(uevent, 1, strlen(uevent), f);
        fclose(f);
    }
}

static void remove_tree(const char *root)
{
    /* Two levels deep is all this test makes: dir/hidrawN/device/uevent */
    char path[512];
    for (int i = 0; i < 64; ++i) {
        char node[64];
        char device_dir[512];

        SDL_snprintf(node, sizeof(node), "%s/hidraw%d", root, i);
        SDL_snprintf(path, sizeof(path), "%s/device/uevent", node);
        remove(path);
        SDL_snprintf(device_dir, sizeof(device_dir), "%s/device", node);
        remove(device_dir);
        remove(node);
    }
    remove(root);
}

int main(int argc, char **argv)
{
    SDLop_HID_Device dev;
    char root[256];
    char uevent[1024];

    (void)argc;
    (void)argv;

    /* ---- 1. uevent parsing --------------------------------------------- */
    {
        const char *ds4_usb =
            "DRIVER=playstation\n"
            "HID_ID=0003:0000054C:000005C4\n"
            "HID_NAME=Sony Interactive Entertainment Wireless Controller\n"
            "HID_PHYS=usb-0000:00:14.0-1/input3\n"
            "HID_UNIQ=\n";

        CHECK(SDLOP_HID_ParseUevent(ds4_usb, &dev), "a DS4 uevent must be accepted");
        CHECK(dev.model == SDLOP_PS_DS4, "it must be recognised as a DS4, got %d", dev.model);
        CHECK(dev.bus == 0x0003, "the bus must be USB (3), got 0x%04x", dev.bus);
        CHECK(dev.vendor == 0x054c, "the vendor must be Sony, got 0x%04x", dev.vendor);
        CHECK(dev.product == 0x05c4, "the product must be 0x05c4, got 0x%04x", dev.product);
        CHECK(SDL_strcmp(dev.phys, "usb-0000:00:14.0-1/input3") == 0,
              "HID_PHYS must be captured, got '%s'", dev.phys);
        CHECK(dev.uniq[0] == '\0', "an empty HID_UNIQ must stay empty");
        CHECK(SDL_strcmp(dev.name, "Sony Interactive Entertainment Wireless Controller") == 0,
              "HID_NAME must be captured, got '%s'", dev.name);
    }

    {
        const char *ds5_bt =
            "DRIVER=playstation\n"
            "HID_ID=0005:0000054C:00000CE6\n"
            "HID_NAME=DualSense Wireless Controller\n"
            "HID_PHYS=a0:ab:51:11:22:33\n"
            "HID_UNIQ=a0:ab:51:11:22:33\n";

        CHECK(SDLOP_HID_ParseUevent(ds5_bt, &dev), "a DualSense uevent must be accepted");
        CHECK(dev.model == SDLOP_PS_DS5, "it must be recognised as a DualSense, got %d", dev.model);
        CHECK(dev.bus == 0x0005, "the bus must be Bluetooth (5), got 0x%04x", dev.bus);
        CHECK(SDL_strcmp(dev.uniq, "a0:ab:51:11:22:33") == 0,
              "HID_UNIQ must be captured, got '%s'", dev.uniq);
    }

    /* A Sony product this backend does not drive (a PS3 pad) must be refused,
     * not claimed with a driver that would send it the wrong reports. */
    CHECK(SDLOP_HID_ParseUevent("HID_ID=0003:0000054C:0000026B\n", &dev) == false,
          "an unhandled Sony product must be refused rather than claimed");

    CHECK(SDLOP_HID_ParseUevent("HID_ID=0003:0000046D:0000C52B\n", &dev) == false,
          "a non-Sony vendor must be refused");

    CHECK(SDLOP_HID_ParseUevent("HID_NAME=nothing useful\n", &dev) == false,
          "a uevent without HID_ID must be refused");

    CHECK(SDLOP_HID_ParseUevent("HID_ID=garbage\n", &dev) == false,
          "a malformed HID_ID must be refused");

    CHECK(SDLOP_HID_ParseUevent(NULL, &dev) == false, "a null text must be refused");
    CHECK(SDLOP_HID_ParseUevent("HID_ID=0003:0000054C:000005C4\n", NULL) == false,
          "a null output must be refused");

    /* A name longer than the buffer must be truncated, not overrun. */
    {
        char big[512];
        SDL_snprintf(big, sizeof(big), "HID_ID=0003:0000054C:000005C4\nHID_NAME=");
        for (int i = 0; i < 400; ++i) {
            SDL_strlcat(big, "x", sizeof(big));
        }
        SDL_strlcat(big, "\n", sizeof(big));
        CHECK(SDLOP_HID_ParseUevent(big, &dev), "a long name must still parse");
        CHECK(SDL_strlen(dev.name) == sizeof(dev.name) - 1,
              "the name must be truncated to the buffer, got %d bytes",
              (int)SDL_strlen(dev.name));
    }

    /* ---- 2. enumeration over a fake tree -------------------------------- */
    make_tree_root(root, sizeof(root));

    SDL_snprintf(uevent, sizeof(uevent),
                 "HID_ID=0003:0000054C:000005C4\nHID_NAME=DS4\nHID_PHYS=usb-1/input3\nHID_UNIQ=\n");
    add_node(root, "hidraw0", uevent);
    /* Same physical pad, a second report node: a DS4 exposes more than one. */
    SDL_snprintf(uevent, sizeof(uevent),
                 "HID_ID=0003:0000054C:000005C4\nHID_NAME=DS4\nHID_PHYS=usb-1/input3\nHID_UNIQ=\n");
    add_node(root, "hidraw1", uevent);
    /* A different pad. */
    SDL_snprintf(uevent, sizeof(uevent),
                 "HID_ID=0005:0000054C:00000CE6\nHID_NAME=DS5\nHID_PHYS=bt-2\nHID_UNIQ=aa:bb\n");
    add_node(root, "hidraw2", uevent);
    /* Something this backend must ignore. */
    SDL_snprintf(uevent, sizeof(uevent),
                 "HID_ID=0003:0000046D:0000C52B\nHID_NAME=Keyboard\nHID_PHYS=usb-3\nHID_UNIQ=\n");
    add_node(root, "hidraw3", uevent);

    {
        SDLop_HID_Device found[16];
        int count = 0;

        CHECK(SDLOP_HID_Enumerate(root, found, 16, &count), "enumeration must succeed");
        CHECK(count == 3, "three Sony nodes must be found (the keyboard ignored), got %d", count);

        /* Names come back as sysfs node names, not paths. */
        for (int i = 0; i < count; ++i) {
            CHECK(SDL_strncmp(found[i].node, "hidraw", 6) == 0,
                  "a node name must be the hidraw name, got '%s'", found[i].node);
        }

        /* Two of the three share a HID_PHYS, so there are two physical pads. */
        CHECK(SDLOP_HID_CountDistinctPads(found, count) == 2,
              "two distinct pads must be counted, got %d",
              SDLOP_HID_CountDistinctPads(found, count));

        /* max_out must be honoured, not overrun. */
        {
            SDLop_HID_Device small[2];
            int small_count = 0;
            CHECK(SDLOP_HID_Enumerate(root, small, 2, &small_count),
                  "a small output array must still enumerate");
            CHECK(small_count <= 2, "enumeration must not exceed max_out, got %d", small_count);
        }
    }

    remove_tree(root);

    /* ---- 3. a missing sysfs directory is not an error -------------------- */
    {
        SDLop_HID_Device found[4];
        int count = -1;
        CHECK(SDLOP_HID_Enumerate("/tmp/definitely_not_here_12345", found, 4, &count),
              "a missing hidraw class must not be an error: most systems have no pads");
        CHECK(count == 0, "a missing class must report zero devices, got %d", count);
    }

    /* ---- 4. bad arguments ------------------------------------------------ */
    {
        SDLop_HID_Device found[4];
        int count = 0;
        CHECK(SDLOP_HID_Enumerate(NULL, found, 4, &count) == false, "a null root must be refused");
        CHECK(SDLOP_HID_Enumerate("/sys", NULL, 4, &count) == false, "a null output must be refused");
        CHECK(SDLOP_HID_Enumerate("/sys", found, 0, &count) == false,
              "a zero-capacity output must be refused");
    }

    if (failures == 0) {
        printf("test_hidraw_conn: all checks passed\n");
        return 0;
    }
    printf("test_hidraw_conn: %d check(s) failed\n", failures);
    return 1;
}
