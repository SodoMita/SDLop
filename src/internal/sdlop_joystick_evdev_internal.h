/* SDLop - shared evdev-joystick backend state/helpers across the split
 * TUs (SDL_joystick_evdev.c, SDL_joystick_evdev_scan.c,
 * SDL_joystick_evdev_read.c). */
#ifndef sdlop_joystick_evdev_internal_h_
#define sdlop_joystick_evdev_internal_h_

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "internal/sdlop_internal.h"
#include "internal/sdlop_joystick_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SDLOP_MAX_EVDEV_JOYSTICKS 64
#define SDLOP_MAX_NAME 128
#define SDLOP_MAX_AXES 16
#define SDLOP_MAX_BUTTONS 64
#define SDLOP_MAX_HATS 4
#define SDLOP_RESCAN_NS (3000ull * 1000000ull)
#define SDLOP_EVDEV_STANDARD_GRAVITY 9.80665f
#define SDLOP_EVDEV_DEG2RAD          0.017453292519943295f
#define SDLOP_EVDEV_ACCEL_RES_DEFAULT 8192.0f  /* counts per g */
#define SDLOP_EVDEV_GYRO_RES_DEFAULT  1024.0f  /* counts per deg/s */

typedef struct SDLOP_EvdevJoystick
{
    int fd;
    char path[PATH_MAX];
    dev_t rdev;
    /* EVIOCGUNIQ (the pad's MAC on Bluetooth, empty on USB) and EVIOCGPHYS.
     * Two controllers of the same model share vendor, product and bus, so
     * those three alone cannot say which evdev node belongs to which physical
     * pad. These can. Empty when the kernel does not provide them. */
    char uniq[64];
    char phys[96];
    SDL_Joystick *joystick;
    int hat_raw[SDLOP_MAX_HATS][2];
    int hat_min[SDLOP_MAX_HATS][2];
    int hat_max[SDLOP_MAX_HATS][2];
    /* One frame of sensor axes, accumulated between SYN_REPORTs. Index 0 is
     * the accelerometer (ABS_X/Y/Z), 1 the gyroscope (ABS_RX/RY/RZ). */
    float sensor_value[2][3];
    bool sensor_pending[2];
    /* absinfo.resolution per sensor axis: converts a raw code to m/s^2 or
     * deg/s. Filled from the kernel at add time. */
    float sensor_res[2][3];
    /* Force feedback: kernel effect id (-1 until one is uploaded), plus the
     * last values so a "stop" can be recognised without an upload. */
    int ff_effect_id;
    Uint16 ff_low;
    Uint16 ff_high;
    struct SDLOP_EvdevJoystick *next;
} SDLOP_EvdevJoystick;

typedef struct SDLOP_SuppressedDevice
{
    char path[PATH_MAX];
    Uint16 vendor;
    Uint16 product;
    Uint16 bus;
    char uniq[64];   /* for a diagnostic: which pad this node belonged to */
    struct SDLOP_SuppressedDevice *next;
} SDLOP_SuppressedDevice;

typedef struct SDLOP_RejectedDevice
{
    char path[PATH_MAX];
    dev_t rdev;
    ino_t ino;
    struct timespec ctime;
    struct SDLOP_RejectedDevice *next;
} SDLOP_RejectedDevice;

extern SDLOP_EvdevJoystick *devices;
extern bool initialized;
extern Uint64 last_scan_ns;
extern time_t last_input_dir_mtime;
extern int inotify_fd;
extern SDLOP_SuppressedDevice *suppressed_devices;
extern SDLOP_RejectedDevice *rejected;

bool suppressed_known(const char *path);
Sint16 scale_axis(int value, int min, int max);
Uint8 hat_from_raw(int x, int y, int xmin, int xmax, int ymin, int ymax);
bool probe_device(const char *path, bool fd_writable, SDLop_JoystickDeviceDesc *desc, char *name_out,
                         SDLop_JoystickAxisInfo *axes, Sint16 *axes_initial, int *num_axes,
                         Uint16 *buttons, bool *buttons_initial, int *num_buttons,
                         SDLop_JoystickHatInfo *hats, Uint8 *hats_initial,
                         int hat_min[SDLOP_MAX_HATS][2], int hat_max[SDLOP_MAX_HATS][2],
                         int *num_hats, int fd);
void remove_device(SDLOP_EvdevJoystick *dev);
void scan_devices(void);
void maybe_scan_devices(void);
void init_inotify(void);
void quit_inotify(void);
void drain_inotify(void);
void clear_rejected_devices(void);

#endif /* sdlop_joystick_evdev_internal_h_ */
