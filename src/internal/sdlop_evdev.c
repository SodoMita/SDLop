/*
  SDLop - asyncinput-style low-latency evdev input worker.

  A dedicated background thread:
    - opens every readable /dev/input/event* device
    - epoll_wait()s and batch-reads struct input_event
    - publishes each event (native codes, kernel timestamp) to:
        1. user callbacks (invoked right here - lowest latency)
        2. an SPSC lock-free ring drained by SDL_PumpEvents()
        3. an SPSC lock-free ring drained by SDLop_PollRawEvents()
    - signals an eventfd so SDL_WaitEvent() wakes up immediately

  No locks on the hot path, no allocation per event.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"
#include "internal/sdlop_evdev_internal.h"


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <linux/vt.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

SDLOP_RawState raw;
SDLOP_ChordState chord = { .vt_fd = -1 };
SDLOP_AbsState abs_state[SDLOP_MAX_DEVICES];



/* ------------------------------------------------------------------ */
/* Device discovery                                                    */
/* ------------------------------------------------------------------ */

 bool test_bit(const unsigned long *bits, unsigned int bit)
{
    return (bits[bit / (8 * sizeof(unsigned long))] >> (bit % (8 * sizeof(unsigned long)))) & 1ul;
}

/* Close every device and release the per-sensor name copy. Used on all
 * teardown paths, including cold-open failures that never started a worker. */
static void close_all_devices(void)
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

/* ------------------------------------------------------------------ */
/* Init / Quit                                                         */
/* ------------------------------------------------------------------ */

/* The video driver being initialised (sdlop.video is still NULL while a
   console driver probes the keyboard from its Init) has its own input. */
static bool video_has_window_system_input(void)
{
    return sdlop.video && sdlop.video->window_system_input;
}

/* Input source policy, read when the worker starts (SDL_Init):
     SDLOP_DISABLE_RAW_INPUT=1  never (kept for compatibility)
     SDLOP_RAW_INPUT=1|0        force on / off
     unset                      console drivers: on; X11/Wayland: off
   Empty values count as unset: `VAR=` is how a caller forwards an unset knob
   (the QEMU guest does exactly that).

   sensors_on carves out one exception to the winsys-default-off rule: a
   sensor (e.g. an accelerometer) never competes with window-system
   keyboard/mouse input the way a full evdev takeover would, so gating it
   behind the same "window system owns input, stay out unless asked" policy
   as keyboard/mouse never made sense for sensors specifically. This matters
   most on Android: SDLOP_Android_VideoDevice always sets
   window_system_input (its own SurfaceView/JNI path owns the physical
   keyboard, mouse and touch), so winsys is always true there, and without
   this exception SDL_INIT_SENSOR would never even attempt evdev - leaving
   the SensorManager JNI bridge (sdlop_android.c) as the only accelerometer
   source even on a rooted device where real evdev data is available and
   preferable (lower latency, no JNI hop). On a non-rooted device the
   opendir("/dev/input") attempt this enables is a fast, harmless no-op:
   SELinux denies app-UID processes directory access outright, so detection
   collapses to zero sensors found, exactly like today. An explicit
   SDLOP_RAW_INPUT=0 (or SDLOP_DISABLE_RAW_INPUT=1, checked above) still
   opts out entirely. open_input_devices() keeps this sensors-only: see its
   is_keyboard/is_pointer rejection under __ANDROID__ below, which stops a
   rooted device's USB/OTG keyboard or mouse from also being classified and
   leaking into event dispatch through this path - only real sensors come
   out of an Android-triggered scan. */
 bool raw_input_wanted(bool winsys, bool sensors_on)
{
    if (SDLOP_HintFlag("SDLOP_DISABLE_RAW_INPUT", false)) {
        return SDL_SetError("disabled by SDLOP_DISABLE_RAW_INPUT");
    }
#ifdef __ANDROID__
    if (sensors_on) {
        if (!SDLOP_HintFlag("SDLOP_RAW_INPUT", true)) {
            return SDL_SetError("disabled by SDLOP_RAW_INPUT");
        }
        return true;
    }
#else
    (void)sensors_on;
#endif
    if (!SDLOP_HintFlag("SDLOP_RAW_INPUT", !winsys)) {
        return SDL_SetError(winsys ? "window-system input in use (set SDLOP_RAW_INPUT=1 for evdev)"
                                   : "disabled by SDLOP_RAW_INPUT");
    }
    return true;
}

#ifdef SDLOP_THREADS_BACKEND
static bool spawn_device_thread(int index)
{
    raw.devices[index].thread_started = false;
    if (pthread_create(&raw.devices[index].thread, NULL, device_thread_main,
                       (void *)(intptr_t)index) != 0) {
        return false;
    }
    raw.devices[index].thread_started = true;
    return true;
}
#endif

bool raw_input_init(bool sensors_on)
{
    const bool winsys = video_has_window_system_input();
    if (raw.running) {
        if (raw.winsys == winsys) {
            return true;
        }
        /* a console driver probed the keyboard, then failed and a window
           system took over: re-decide under the window-system policy */
        SDLOP_RawInputQuit();
    }
    if (!raw_input_wanted(winsys, sensors_on)) {
        return false;
    }
    memset(&raw, 0, sizeof(raw));
    raw.sensors_on = sensors_on;
    raw.hotplug_fd = -1;
    atomic_init(&raw.running, false);
    atomic_init(&raw.callbacks, NULL);
    atomic_init(&raw.sensor_rescan_request, false);
    atomic_init(&raw.event_count, 0);
    atomic_init(&raw.sdl_dropped, 0);
    atomic_init(&raw.poll_dropped, 0);
    atomic_init(&raw.resync_requests, 0);
    raw.winsys = winsys;
    for (unsigned code = 0; code <= SDLOP_EVDEV_KEY_MAX; code++) {
        SDL_Scancode sc = (SDL_Scancode)sdlop_evdev_to_scancode[code];
        if (sc != SDL_SCANCODE_UNKNOWN) {
            raw.alias_next[code] = raw.alias_head[sc];
            raw.alias_head[sc] = (Uint16)(code + 1);
        }
    }
    pthread_mutex_init(&raw.cb_mutex, NULL);
#ifdef SDLOP_THREADS_BACKEND
    pthread_mutex_init(&raw.publish_mutex, NULL);
    {
        struct timespec mono, real;
        clock_gettime(CLOCK_MONOTONIC, &mono);
        clock_gettime(CLOCK_REALTIME, &real);
        Uint64 m = (Uint64)mono.tv_sec * 1000000000ull + (Uint64)mono.tv_nsec;
        Uint64 r = (Uint64)real.tv_sec * 1000000000ull + (Uint64)real.tv_nsec;
        raw.rt_offset_ns = r - m;
    }
#endif

    SDLOP_RingInit(&raw.sdl_ring, raw.sdl_ring_storage, SDLOP_SDL_RING_SIZE, sizeof(SDLop_RawEvent));
    SDLOP_RingInit(&raw.poll_ring, raw.poll_ring_storage, SDLOP_POLL_RING_SIZE, sizeof(SDLop_RawEvent));

    if (sdlop.wake_fd < 0) {
        sdlop.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }

#ifndef SDLOP_THREADS_BACKEND
    raw.epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (raw.epoll_fd < 0) {
        pthread_mutex_destroy(&raw.cb_mutex);
        return SDL_SetError("epoll_create1 failed: %s", strerror(errno));
    }

    raw.control_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (raw.control_fd < 0) {
        close(raw.epoll_fd);
        raw.epoll_fd = -1;
        pthread_mutex_destroy(&raw.cb_mutex);
        return SDL_SetError("eventfd failed: %s", strerror(errno));
    }
    {
        struct epoll_event ev;
        ev.events = EPOLLIN;
        ev.data.u32 = 0xFFFFFFFFu; /* control channel */
        if (epoll_ctl(raw.epoll_fd, EPOLL_CTL_ADD, raw.control_fd, &ev) < 0) {
            close(raw.control_fd);
            close(raw.epoll_fd);
            raw.control_fd = raw.epoll_fd = -1;
            pthread_mutex_destroy(&raw.cb_mutex);
            return SDL_SetError("epoll_ctl failed: %s", strerror(errno));
        }
    }
    /* evdev hotplug: inotify on /dev/input, handled on the worker. Best
     * effort: no hotplug source simply means no runtime re-scan. */
    raw.hotplug_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (raw.hotplug_fd >= 0) {
        uint32_t mask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB;
        if (inotify_add_watch(raw.hotplug_fd, "/dev/input", mask) < 0) {
            close(raw.hotplug_fd);
            raw.hotplug_fd = -1;
        } else {
            struct epoll_event ev;
            ev.events = EPOLLIN;
            ev.data.u32 = 0xFFFFFFFEu; /* hotplug channel */
            if (epoll_ctl(raw.epoll_fd, EPOLL_CTL_ADD, raw.hotplug_fd, &ev) < 0) {
                close(raw.hotplug_fd);
                raw.hotplug_fd = -1;
            }
        }
    }
#endif /* !SDLOP_THREADS_BACKEND */

    if (open_input_devices(sensors_on) == 0) {
        close(raw.control_fd);
        close(raw.epoll_fd);
        raw.control_fd = raw.epoll_fd = -1;
        if (raw.hotplug_fd >= 0) { close(raw.hotplug_fd); raw.hotplug_fd = -1; }
        pthread_mutex_destroy(&raw.cb_mutex);
        return SDL_SetError("No readable /dev/input devices (need root or the 'input' group); falling back to window-system input");
    }

#ifdef __ANDROID__
    /* The sensors_on-on-Android path (see raw_input_wanted()) never takes
       over keyboard/mouse - open_input_devices() already refuses to
       classify/keep anything but sensor devices for it below - so
       have_keyboard and have_pointer are always false here and the
       "never mix" rule below would otherwise unconditionally (and
       incorrectly) shut sensor-only discovery down. */
    if (winsys && !sensors_on && !(raw.have_keyboard && raw.have_pointer)) {
#else
    if (winsys && !(raw.have_keyboard && raw.have_pointer)) {
#endif
        /* never mix: evdev replaces the window system's keyboard *and* mouse
           or neither of them */
        const bool kb = raw.have_keyboard;
        close_all_devices();
        close(raw.control_fd);
        close(raw.epoll_fd);
        raw.control_fd = raw.epoll_fd = -1;
        if (raw.hotplug_fd >= 0) { close(raw.hotplug_fd); raw.hotplug_fd = -1; }
        pthread_mutex_destroy(&raw.cb_mutex);
        return SDL_SetError("SDLOP_RAW_INPUT needs a readable keyboard and pointer (no %s); using window-system input",
                            kb ? "pointer" : "keyboard");
    }

    raw.running = true;
#ifdef SDLOP_THREADS_BACKEND
    for (int i = 0; i < raw.num_devices; ++i) {
        if (!spawn_device_thread(i)) {
            raw.running = false;
            for (int j = 0; j < i; ++j) {
                pthread_cancel(raw.devices[j].thread);
                pthread_join(raw.devices[j].thread, NULL);
                raw.devices[j].thread_started = false;
            }
            close_all_devices();
            pthread_mutex_destroy(&raw.publish_mutex);
            pthread_mutex_destroy(&raw.cb_mutex);
            return SDL_SetError("Could not start device input threads");
        }
    }
    raw.supervisor_fd = eventfd(0, EFD_CLOEXEC);
    if (raw.supervisor_fd < 0 ||
        pthread_create(&raw.supervisor_thread, NULL, supervisor_main, NULL) != 0) {
        raw.running = false;
        for (int j = 0; j < raw.num_devices; ++j) {
            pthread_cancel(raw.devices[j].thread);
            pthread_join(raw.devices[j].thread, NULL);
            raw.devices[j].thread_started = false;
        }
        if (raw.supervisor_fd >= 0) {
            close(raw.supervisor_fd);
            raw.supervisor_fd = -1;
        }
        close_all_devices();
        pthread_mutex_destroy(&raw.publish_mutex);
        pthread_mutex_destroy(&raw.cb_mutex);
        return SDL_SetError("Could not start input supervisor thread");
    }
    raw.supervisor_started = true;
#else
    if (pthread_create(&raw.thread, NULL, worker_main, NULL) != 0) {
        raw.running = false;
        close_all_devices();
        close(raw.control_fd);
        close(raw.epoll_fd);
        raw.control_fd = raw.epoll_fd = -1;
        pthread_mutex_destroy(&raw.cb_mutex);
        return SDL_SetError("Could not start input worker thread");
    }
#endif

    SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                "SDLop raw input: %d device(s)%s%s%s",
                raw.num_devices,
                raw.have_keyboard ? " [keyboard]" : "",
                raw.have_pointer ? " [pointer]" : "",
                winsys ? ", replacing window-system keyboard and mouse" : "");
    return true;
}

bool SDLOP_RawInputInit(void)
{
    return raw_input_init(raw.sensors_on);
}

void SDLOP_RawInputQuit(void)
{
    if (!raw.running) {
        return;
    }
    raw.running = false;
#ifdef SDLOP_THREADS_BACKEND
    if (raw.supervisor_started) {
        uint64_t one = 1;
        ssize_t result;
        do {
            result = write(raw.supervisor_fd, &one, sizeof(one));
        } while (result < 0 && errno == EINTR);
        pthread_join(raw.supervisor_thread, NULL); /* cancels + joins readers */
        raw.supervisor_started = false;
    }
    if (raw.supervisor_fd >= 0) {
        close(raw.supervisor_fd);
        raw.supervisor_fd = -1;
    }
#else
    /* wake the worker via its control eventfd, then join */
    if (raw.control_fd >= 0) {
        uint64_t one = 1;
        ssize_t result;
        do {
            result = write(raw.control_fd, &one, sizeof(one));
        } while (result < 0 && errno == EINTR);
    }
    pthread_join(raw.thread, NULL);
#endif
    close_all_devices();
    if (raw.control_fd >= 0) {
        close(raw.control_fd);
        raw.control_fd = -1;
    }
    if (raw.epoll_fd >= 0) {
        close(raw.epoll_fd);
        raw.epoll_fd = -1;
    }
    if (raw.hotplug_fd >= 0) {
        close(raw.hotplug_fd);
        raw.hotplug_fd = -1;
    }
    raw.winsys = false;
    SDLOP_CallbackSet *set = atomic_load_explicit(&raw.callbacks, memory_order_relaxed);
    while (set) {
        SDLOP_CallbackSet *previous = set->previous;
        free(set);
        set = previous;
    }
    atomic_store_explicit(&raw.callbacks, NULL, memory_order_relaxed);
    pthread_mutex_destroy(&raw.cb_mutex);
#ifdef SDLOP_THREADS_BACKEND
    pthread_mutex_destroy(&raw.publish_mutex);
#endif
}

void SDLOP_RawInputAttachConsole(int console_fd)
{
    /* called once the console keyboard belongs to us (K_OFF was set because a
       raw keyboard exists): from here on key events are ours to deliver and
       Ctrl+Alt+Fn is ours to forward */
    chord.vt_fd = console_fd;
    chord.kb_owns_off = (console_fd >= 0);
    chord.modifiers = 0;
    chord.fn_swallowed = 0;
}

void SDLOP_RawInputDetachConsole(void)
{
    /* the console is not ours any more: no key events, no chord handling */
    if (chord.kb_owns_off) {
        SDL_ResetKeyboard(); /* key releases may happen on the other VT */
    }
    chord.kb_owns_off = false;
    chord.vt_fd = -1;
    chord.modifiers = 0;
}

/* Console drivers ask before setting K_OFF. Start the worker here so we
   only take keys away from the kernel after the actual input path works.
   The driver's VT signal mask is already installed and inherited by it. */
bool SDLOP_RawInputHasKeyboard(void)
{
    if (!raw.running && !raw_input_init(raw.sensors_on)) {
        SDL_ClearError(); /* optional: leave the console keyboard usable */
        return false;
    }
    return raw.have_keyboard;
}

bool SDLOP_RawInputIsSource(void)
{
    /* only ever set with both a keyboard and a pointer (see Init) */
    return raw.running && raw.winsys && !raw.source_lost;
}

/* ------------------------------------------------------------------ */
/* SDLop raw API                                                       */
/* ------------------------------------------------------------------ */

bool SDLop_RegisterRawEventCallback(SDLop_RawEventCallback cb, void *userdata)
{
    if (!cb) {
        return SDL_SetError("NULL callback");
    }
    pthread_mutex_lock(&raw.cb_mutex);
    SDLOP_CallbackSet *old = atomic_load_explicit(&raw.callbacks, memory_order_relaxed);
    int count = old ? old->count : 0;
    if (count >= SDLOP_MAX_CALLBACKS) {
        pthread_mutex_unlock(&raw.cb_mutex);
        return SDL_SetError("Too many raw event callbacks (max %d)", SDLOP_MAX_CALLBACKS);
    }
    SDLOP_CallbackSet *set = (SDLOP_CallbackSet *)calloc(1, sizeof(*set));
    if (!set) {
        pthread_mutex_unlock(&raw.cb_mutex);
        return SDL_OutOfMemory();
    }
    if (old) {
        *set = *old;
    }
    set->entries[count].cb = cb;
    set->entries[count].userdata = userdata;
    set->count = count + 1;
    set->previous = old;
    atomic_store_explicit(&raw.callbacks, set, memory_order_release);
    pthread_mutex_unlock(&raw.cb_mutex);
    /* Old versions remain alive for in-flight worker readers until join. */
    return true;
}

void SDLop_UnregisterRawEventCallback(SDLop_RawEventCallback cb)
{
    pthread_mutex_lock(&raw.cb_mutex);
    SDLOP_CallbackSet *old = atomic_load_explicit(&raw.callbacks, memory_order_relaxed);
    bool found = false;
    for (int i = 0; old && i < old->count; i++) {
        if (old->entries[i].cb == cb) {
            found = true;
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&raw.cb_mutex);
        return; /* no change: no allocation, publication or retained snapshot */
    }
    SDLOP_CallbackSet *set = (SDLOP_CallbackSet *)calloc(1, sizeof(*set));
    if (!set) {
        pthread_mutex_unlock(&raw.cb_mutex);
        return;
    }
    set->count = 0;
    for (int i = 0; i < old->count; i++) {
        if (old->entries[i].cb != cb) {
            set->entries[set->count++] = old->entries[i];
        }
    }
    set->previous = old;
    atomic_store_explicit(&raw.callbacks, set, memory_order_release);
    pthread_mutex_unlock(&raw.cb_mutex);
}

bool SDLop_SetSensorCallback(SDL_SensorID instance_id, SDLop_SensorCallback cb, void *userdata)
{
    if (!cb) {
        return SDL_SetError("NULL callback");
    }
    pthread_mutex_lock(&sdlop_sensor_cb_mutex);
    SDLop_SensorCallbackSet *old = atomic_load_explicit(&sdlop_sensor_callbacks, memory_order_relaxed);
    int count = old ? old->count : 0;
    if (count >= 4) {
        pthread_mutex_unlock(&sdlop_sensor_cb_mutex);
        return SDL_SetError("Too many sensor callbacks (max 4)");
    }
    SDLop_SensorCallbackSet *set = (SDLop_SensorCallbackSet *)calloc(1, sizeof(*set));
    if (!set) {
        pthread_mutex_unlock(&sdlop_sensor_cb_mutex);
        return SDL_OutOfMemory();
    }
    if (old) {
        *set = *old;
    }
    set->entries[count].id = instance_id;
    set->entries[count].cb = cb;
    set->entries[count].userdata = userdata;
    set->count = count + 1;
    set->previous = old;
    atomic_store_explicit(&sdlop_sensor_callbacks, set, memory_order_release);
    pthread_mutex_unlock(&sdlop_sensor_cb_mutex);
    return true;
}

void SDLop_UnsetSensorCallback(SDLop_SensorCallback cb)
{
    pthread_mutex_lock(&sdlop_sensor_cb_mutex);
    SDLop_SensorCallbackSet *old = atomic_load_explicit(&sdlop_sensor_callbacks, memory_order_relaxed);
    bool found = false;
    for (int i = 0; old && i < old->count; i++) {
        if (old->entries[i].cb == cb) {
            found = true;
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&sdlop_sensor_cb_mutex);
        return;
    }
    SDLop_SensorCallbackSet *set = (SDLop_SensorCallbackSet *)calloc(1, sizeof(*set));
    if (!set) {
        pthread_mutex_unlock(&sdlop_sensor_cb_mutex);
        return;
    }
    set->count = 0;
    for (int i = 0; i < old->count; i++) {
        if (old->entries[i].cb != cb) {
            set->entries[set->count++] = old->entries[i];
        }
    }
    set->previous = old;
    atomic_store_explicit(&sdlop_sensor_callbacks, set, memory_order_release);
    pthread_mutex_unlock(&sdlop_sensor_cb_mutex);
}

int SDLop_PollRawEvents(SDLop_RawEvent *events, int max_events)
{
    if (!events || max_events <= 0) {
        return -1;
    }
    return (int)SDLOP_RingPopBatch(&raw.poll_ring, events, (uint32_t)max_events);
}

bool SDLop_RawInputAvailable(void)
{
    return raw.running;
}

Uint64 SDLop_GetRawEventCount(void)
{
    return atomic_load_explicit(&raw.event_count, memory_order_relaxed);
}

bool SDLop_GetRawInputStats(SDLop_RawInputStats *stats)
{
    if (!stats) {
        return SDL_InvalidParamError("stats");
    }
    stats->version = SDLOP_RAW_INPUT_STATS_VERSION;
    stats->size = (Uint32)sizeof(*stats);
    stats->events_seen = atomic_load_explicit(&raw.event_count, memory_order_relaxed);
    stats->sdl_ring_dropped = atomic_load_explicit(&raw.sdl_dropped, memory_order_acquire);
    stats->poll_ring_dropped = atomic_load_explicit(&raw.poll_dropped, memory_order_relaxed);
    return true;
}

void SDLOP_RawInputSetRepeatInfo(Uint32 delay_ms, Uint32 interval_ms)
{
    sdlop.repeat_delay_ms = delay_ms; /* zero is a legal immediate start */
    sdlop.repeat_disabled = interval_ms == 0;
    if (!interval_ms) {
        sdlop.repeat_active = false;
    } else {
        sdlop.repeat_interval_ms = interval_ms;
        if (sdlop.repeat_active) {
            sdlop.repeat_next_ns = SDLOP_MonotonicNS() + (Uint64)delay_ms * 1000000ull;
        }
    }
}
