/* SDLop - evdev device discovery/open. Split from sdlop_evdev.c
   at its section banners. */
#include "internal/sdlop_evdev_internal.h"

/* ------------------------------------------------------------------ */
/* Device discovery                                                    */
/* ------------------------------------------------------------------ */

bool test_bit(const unsigned long *bits, unsigned int bit)
{
    return (bits[bit / (8 * sizeof(unsigned long))] >> (bit % (8 * sizeof(unsigned long)))) & 1ul;
}

/* Close every device and release the per-sensor name copy. Used on all
 * teardown paths, including cold-open failures that never started a worker. */
void close_all_devices(void)
{
    for (int i = 0; i < raw.num_devices; ++i) {
        close(raw.devices[i].fd);
        SDL_free(raw.devices[i].sensor_name);
        raw.devices[i].sensor_name = NULL;
    }
    raw.num_devices = 0;
}

int open_input_devices(bool sensors_on)
{
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        return 0;
    }
    struct dirent *ent;
    int count = 0;
    while ((ent = readdir(dir)) != NULL && raw.num_devices < SDLOP_MAX_DEVICES) {
        if (strncmp(ent->d_name, "event", 5) != 0) {
            continue;
        }
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        /* epoll needs non-blocking fds; the threads backend relies on a
         * genuinely blocking read() in each device thread. */
        int open_flags = O_RDONLY | O_CLOEXEC;
#ifndef SDLOP_THREADS_BACKEND
        open_flags |= O_NONBLOCK;
#endif
        int fd = open(path, open_flags);
        if (fd < 0) {
            continue; /* no permission or busy */
        }

        /* Re-scan (late SDL_INIT_SENSOR while the worker already runs):
         * skip devices the worker already owns, by device number. Only a
         * kernel character-device node carries a meaningful rdev; anything
         * else (a FIFO handed in by a test harness, a non-evdev source)
         * reports 0 for every node, and matching on that would let the
         * first device hide all the later ones. */
        struct stat st;
        dev_t devnum = 0;
        bool have_devnum = false;
        if (fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev != 0) {
            devnum = st.st_rdev;
            have_devnum = true;
        }
        bool already_open = false;
        for (int i = 0; have_devnum && i < raw.num_devices; ++i) {
            if (raw.devices[i].devnum == devnum && !raw.devices[i].dead_fd) {
                already_open = true;
                break;
            }
        }
        if (already_open) {
            close(fd);
            continue;
        }

        /* Select the evdev clock before the first read. Older/non-evdev
         * sources may reject this; only those retain timestamp guessing. */
        int clock_id = CLOCK_MONOTONIC;
        bool clock_monotonic = ioctl(fd, EVIOCSCLOCKID, &clock_id) == 0;

        /* what can this device do? */
        unsigned long evbits[EV_MAX / (8 * sizeof(unsigned long)) + 1] = { 0 };
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) {
            close(fd);
            continue;
        }

        SDLOP_RawDevice *dev = &raw.devices[raw.num_devices];
        memset(dev, 0, sizeof(*dev)); /* a previous rejected fd may have used this slot */
        atomic_init(&dev->disconnected, false);
        atomic_init(&dev->snapshot_ready, false);
        atomic_init(&dev->sensor_instance_id, 0);
        atomic_store_explicit(&dev->is_sensor, false, memory_order_relaxed);
        dev->sensor_non_portable = -1;
        dev->fd = fd;
        dev->index = (Uint32)raw.num_devices;
        dev->clock_monotonic = clock_monotonic;
        dev->devnum = devnum;
        dev->is_keyboard = dev->is_pointer = false;

        bool pointer_button = false, touchpad = false, has_btn_left = false;
        if (test_bit(evbits, EV_KEY)) {
            unsigned long keybits[KEY_MAX / (8 * sizeof(unsigned long)) + 1] = { 0 };
            if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) >= 0) {
                pointer_button = test_bit(keybits, BTN_LEFT) || test_bit(keybits, BTN_TOOL_PEN);
                touchpad = test_bit(keybits, BTN_TOOL_FINGER);
                has_btn_left = test_bit(keybits, BTN_LEFT);
                if (test_bit(keybits, KEY_W) || test_bit(keybits, KEY_A)) {
                    dev->is_keyboard = true;
                }
            }
        }
        if (test_bit(evbits, EV_REL)) {
            unsigned long relbits[REL_MAX / (8 * sizeof(unsigned long)) + 1] = { 0 };
            if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(relbits)), relbits) >= 0) {
                dev->wheel_highres_x = test_bit(relbits, REL_HWHEEL_HI_RES);
                dev->wheel_highres_y = test_bit(relbits, REL_WHEEL_HI_RES);
                if (test_bit(relbits, REL_X) && test_bit(relbits, REL_Y)) {
                    dev->is_pointer = true;
                }
            }
        }

        if (test_bit(evbits, EV_ABS) && pointer_button && !touchpad) {
            unsigned long props[INPUT_PROP_MAX / (8 * sizeof(unsigned long)) + 1] = { 0 };
            /* Legacy devices may not implement EVIOCGPROP. Direct touch
             * surfaces need a touch translator, not mouse emulation here. */
            (void)ioctl(fd, EVIOCGPROP(sizeof(props)), props);
            unsigned long bits[ABS_MAX / (8 * sizeof(unsigned long)) + 1] = { 0 };
            if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(bits)), bits) >= 0 &&
                test_bit(bits, ABS_X) && test_bit(bits, ABS_Y) &&
                !test_bit(bits, ABS_MT_POSITION_X) && !test_bit(props, INPUT_PROP_DIRECT)) { /* not a multitouch translator */
                bool valid = true;
                for (int axis = 0; axis < 2; axis++) {
                    int result;
                    struct input_absinfo initial = { 0 };
                    struct input_absinfo *info = &initial;
                    do {
                        result = ioctl(fd, EVIOCGABS(ABS_X + axis), info);
                    } while (result < 0 && errno == EINTR);
                    if (result < 0 || info->maximum <= info->minimum) { valid = false; }
                    dev->abs_min[axis] = info->minimum;
                    dev->abs_max[axis] = info->maximum;
                    dev->abs_range[axis] = info->maximum - info->minimum;
                }
                dev->has_abs = valid;
                dev->is_pointer |= valid;
                /* a touchscreen with no BTN_LEFT reports contact as BTN_TOUCH;
                 * that contact is this device's left button. BTN_LEFT lives in
                 * the EV_KEY bitmap, not the EV_ABS one `bits` holds -- reading
                 * it from `bits` was out of bounds. */
                dev->touch_is_left = !has_btn_left;
            }
        }

        /* Sensor classification (only when the sensor source is on, and
         * only on the cold open path: one cheap ioctl set per device, no
         * hot-path cost. A device that is neither keyboard, pointer nor
         * sensor is still rejected below - exactly as before. */
        bool is_sensor = false;
        SDL_SensorType sensor_type = SDL_SENSOR_UNKNOWN;
        int sensor_axis_base = ABS_X;
        int sensor_axes = 0, sensor_axis_count = 0;
        char sensor_name[256] = "evdev sensor";
        if (sensors_on && test_bit(evbits, EV_ABS)) {
            unsigned long props[INPUT_PROP_MAX / (8 * sizeof(unsigned long)) + 1] = { 0 };
            (void)ioctl(fd, EVIOCGPROP(sizeof(props)), props);
            unsigned long absbits[ABS_MAX / (8 * sizeof(unsigned long)) + 1] = { 0 };
            if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
                bool accel = test_bit(props, INPUT_PROP_ACCELEROMETER) ||
                             (test_bit(absbits, ABS_X) && test_bit(absbits, ABS_Y) && test_bit(absbits, ABS_Z) &&
                              !pointer_button && !touchpad && !test_bit(absbits, ABS_MT_POSITION_X) &&
                              !test_bit(evbits, EV_KEY));
                bool gyro = !accel && test_bit(absbits, ABS_RX) && test_bit(absbits, ABS_RY) && test_bit(absbits, ABS_RZ);
                if (accel || gyro) {
                    is_sensor = true;
                    sensor_type = accel ? SDL_SENSOR_ACCEL : SDL_SENSOR_GYRO;
                    /* SDL exposes exactly three values for both sensor types:
                     * accelerometers use ABS_X/Y/Z, gyroscopes ABS_RX/RY/RZ.
                     * Number the axes from the type's first evdev code so
                     * readings (and SDL_SensorEvent.data) always start at
                     * data[0], regardless of which ABS range the driver uses. */
                    sensor_axis_base = accel ? ABS_X : ABS_RX;
                    for (int axis = 0; axis < 3; ++axis) {
                        if (test_bit(absbits, (unsigned int)(sensor_axis_base + axis))) {
                            sensor_axes |= 1 << axis;
                            sensor_axis_count++;
                        }
                    }
                    (void)ioctl(fd, EVIOCGNAME(sizeof(sensor_name)), sensor_name);
                }
            }
        }
        if (is_sensor) {
            dev->sensor_type = sensor_type;
            dev->sensor_axis_base = sensor_axis_base;
            dev->sensor_axes = sensor_axes;
            dev->sensor_axis_count = sensor_axis_count;
            atomic_store_explicit(&dev->sensor_instance_id, 0, memory_order_relaxed);
            dev->sensor_name = SDL_strdup(sensor_name);
            if (!dev->sensor_name) {
                close(fd);
                continue;
            }
            /* Publish the fully initialized slot BEFORE the fd becomes
             * visible to epoll. Once the worker can receive an event for
             * this fd it must already see the sensor classification; an
             * is_sensor store after epoll_ctl(ADD) leaves a window where
             * sensor records are misread as ordinary input. */
            atomic_store_explicit(&dev->is_sensor, true, memory_order_release);
        }

#ifdef __ANDROID__
        /* A sensors_on-triggered scan on Android (see raw_input_wanted())
         * is only ever reached through SDLOP_EvdevSensorsInit() - never
         * through the keyboard/mouse raw-input entry points console
         * drivers use - so it must never surface as a second keyboard or
         * mouse source. Android's own SurfaceView/JNI path already owns
         * physical keyboard, mouse and touch (sdlop_android.c); letting a
         * rooted device's USB/OTG keyboard or mouse through here as well
         * would double-deliver (or conflict with) those events. Reject
         * anything that is not a real sensor outright, before the general
         * keyboard-or-pointer-or-sensor check below (which exists for the
         * desktop console-driver raw-input path and must stay unchanged
         * there). */
        if (sensors_on && !is_sensor) {
            close(fd);
            continue;
        }
#endif
        if (!dev->is_keyboard && !dev->is_pointer && !is_sensor) {
            close(fd);
            continue; /* not interesting for windowing+input core */
        }

#ifdef SDLOP_THREADS_BACKEND
        /* No readiness registration: the device thread blocks in read(). */
#else
        struct epoll_event ev;
        ev.events = EPOLLIN;
        ev.data.u32 = dev->index;
        if (epoll_ctl(raw.epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
            close(fd);
            if (is_sensor && dev->sensor_name) {
                SDL_free(dev->sensor_name);
                dev->sensor_name = NULL;
                atomic_store_explicit(&dev->is_sensor, false, memory_order_relaxed);
            }
            continue;
        }
#endif
        raw.have_keyboard |= dev->is_keyboard;
        raw.have_pointer |= dev->is_pointer;
        raw.num_devices++;
        count++;
    }
    closedir(dir);
    return count;
}
