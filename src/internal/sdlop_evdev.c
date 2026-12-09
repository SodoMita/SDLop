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
#include "internal/sdlop_ring.h"
#include "internal/scancode_evdev.h"

#include <SDL3/SDL_sensor.h>

/* Ring marker: worker -> main thread "sensor report published".
   EV_* codes live in 0x00..0x1F; this value never collides. */
#define SDLOP_EV_SENSOR 0xFFFD
/* Control-channel token asking the worker to re-scan /dev/input for sensors.
 * The worker owns the device array, so main must never open devices while it
 * is running. */
#define SDLOP_CONTROL_RESCAN 2

#if defined(__GNUC__) || defined(__clang__)
#define SDLOP_PREDICT_FALSE(x) __builtin_expect(!!(x), 0)
#else
#define SDLOP_PREDICT_FALSE(x) (x)
#endif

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

#define SDLOP_MAX_DEVICES     32
#define SDLOP_MAX_EPOLL_EVENTS 16
/* Bounded burst headroom: 32K native records is ~171ms at 64K two-axis
 * reports/s, or ~20ms at 1.6M records/s. Init clears/prefaults this storage
 * before starting the worker; publication still does exactly the same work. */
#define SDLOP_SDL_RING_SIZE   32768 /* power of two */
#define SDLOP_POLL_RING_SIZE  32768 /* power of two */
#define SDLOP_MAX_CALLBACKS   8
#define SDLOP_MAX_EVENTS_PER_READ 64
#define SDLOP_MAX_READS_PER_DEVICE 32 /* bound wakeup/control starvation */
#define SDLOP_KEY_WORDS (KEY_MAX / (8 * sizeof(unsigned long)) + 1)

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

typedef struct SDLOP_RawDevice
{
    int fd;
    Uint32 index;
    bool is_keyboard;
    bool is_pointer;
    bool clock_monotonic; /* EVIOCSCLOCKID succeeded for this fd */
    bool has_abs;
    _Atomic bool is_sensor; /* published before epoll_ctl ADD; worker acquires */
    SDL_SensorType sensor_type;
    int sensor_non_portable;  /* -1 when unknown */
    int sensor_axis_base;     /* ABS_X (accel) or ABS_RX (gyro): axis code 0 */
    int sensor_axes;          /* bitmask relative to sensor_axis_base */
    int sensor_axis_count;
    char *sensor_name;        /* main-owned, worker never touches */
    float sensor_accum[6];    /* worker-only: current report accumulation */
    float sensor_data[16];    /* worker writes, main reads after ring acquire */
    Uint64 sensor_timestamp_ns;
    _Atomic SDL_SensorID sensor_instance_id; /* main assigns, worker reads */
    dev_t devnum;             /* st_rdev; duplicate skip on re-scan */
    bool wheel_highres_x, wheel_highres_y; /* immutable capabilities */
    bool dead_fd; /* worker only; fd kept open until join */
    atomic_bool disconnected; /* worker release -> main acquire */
#ifdef SDLOP_THREADS_BACKEND
    pthread_t thread;
    bool thread_started;
#endif

    /* Main-thread SDL adapter state (never touched by the worker). */
    unsigned long keys[SDLOP_KEY_WORDS];
    float hi_res_x, hi_res_y;
    SDL_Window *wheel_focus; /* owner of a partial SDL wheel frame */
    bool removal_done; /* main-thread state release completed */
    int abs_min[2], abs_max[2];
    int abs_range[2]; /* abs_max - abs_min, kept for the abs_motion scaling */
    bool touch_is_left; /* BTN_TOUCH with no BTN_LEFT is this device's left button */
    bool abs_recovered;
    bool syncing, wait_report, requested;
    Uint64 retry_ns;
    unsigned int sync_code;
    uint64_t sync_generation, request_generation;

    /* Worker writes only after a request, then release-publishes ready.
     * Main does not request again until it has finished reading the snapshot.
     * The boundary is the SDL ring head after draining/querying this fd. */
    atomic_bool snapshot_ready;
    bool snapshot_ok;
    unsigned long snapshot_keys[SDLOP_KEY_WORDS];
    struct input_absinfo snapshot_abs[2];
    uint64_t snapshot_boundary, snapshot_dropped;
} SDLOP_RawDevice;

typedef struct SDLOP_CallbackSet
{
    int count;
    struct {
        SDLop_RawEventCallback cb;
        void *userdata;
    } entries[SDLOP_MAX_CALLBACKS];
    /* Immutable ownership chain. The worker never traverses it; reclaim all
     * published versions only after it has joined, without per-event epochs. */
    struct SDLOP_CallbackSet *previous;
} SDLOP_CallbackSet;

static struct
{
    _Atomic bool running; /* worker loop flag: written by main, read by worker */
    pthread_t thread;
    int epoll_fd;
    int control_fd; /* shutdown and slow-path state-query requests */
    int hotplug_fd; /* inotify on /dev/input; -1 if unavailable */
    SDLOP_RawDevice devices[SDLOP_MAX_DEVICES];
    int num_devices;
    bool have_keyboard;
    bool have_pointer;
    bool sensors_on; /* main-thread: SDL_INIT_SENSOR requested the sensor source */
    /* Hot re-scan is performed by the worker itself (see SDLOP_RawInputAddSensors)
     * so main never mutates the device array under the worker's feet. */
    _Atomic bool sensor_rescan_request;
    bool fallback_pending, source_lost; /* main-thread only, all-or-nothing */
    Uint16 alias_head[SDL_SCANCODE_COUNT], alias_next[SDLOP_EVDEV_KEY_MAX + 1];
    Uint16 delivered_code[SDL_SCANCODE_COUNT]; /* native code owning logical down */
    bool winsys; /* started for X11/Wayland: the only SDL input source there */

    /* rings: single producer (worker), single consumer (main thread) */
    _Alignas(SDLOP_CACHELINE) SDLop_RawEvent sdl_ring_storage[SDLOP_SDL_RING_SIZE];
    SDLOP_Ring sdl_ring;
    _Alignas(SDLOP_CACHELINE) SDLop_RawEvent poll_ring_storage[SDLOP_POLL_RING_SIZE];
    SDLOP_Ring poll_ring;

    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t event_count;
    /* Drop snapshots change only after a lossy batch. Keep these separately
     * cached from the per-event count and from main-thread recovery state. */
    _Alignas(SDLOP_CACHELINE) atomic_uint_least64_t sdl_dropped, poll_dropped;
    _Alignas(SDLOP_CACHELINE) atomic_uint resync_requests; /* main -> worker */
    _Alignas(SDLOP_CACHELINE) uint64_t observed_dropped; /* main thread */
    bool have_sync; /* main-thread slow path active */

    /* callbacks (RCU-style snapshot pointer swap) */
    _Alignas(SDLOP_CACHELINE) _Atomic(SDLOP_CallbackSet *) callbacks;
    pthread_mutex_t cb_mutex;
#ifdef SDLOP_THREADS_BACKEND
    /* N device threads publish into the same SPSC rings; serialize just the
     * push + tail-refresh. Callbacks still run outside the lock. */
    pthread_mutex_t publish_mutex;
    Uint64 rt_offset_ns; /* sampled once at init, shared by device threads */
    int supervisor_fd;   /* shutdown token for the supervisor thread */
    pthread_t supervisor_thread;
    bool supervisor_started;
#endif
} raw;

#ifdef SDLOP_THREADS_BACKEND
#define SDLOP_PUBLISH_LOCK()   pthread_mutex_lock(&raw.publish_mutex)
#define SDLOP_PUBLISH_UNLOCK() pthread_mutex_unlock(&raw.publish_mutex)
#else
#define SDLOP_PUBLISH_LOCK()   ((void)0)
#define SDLOP_PUBLISH_UNLOCK() ((void)0)
#endif

/* Console keyboard ownership and the Ctrl+Alt+Fn chord.

   Kept apart from `raw` on purpose: a video driver claims the console during
   its own init. Keep ownership separate from the worker lifecycle. */
static struct
{
    bool kb_owns_off;        /* the console keyboard is in K_OFF because of us */
    int vt_fd;               /* console the chord applies to, or -1 */
    unsigned int modifiers; /* left/right Ctrl and Alt bits */
    Uint16 fn_swallowed;     /* consumed Fn code; swallow its release too */
} chord = { .vt_fd = -1 };

/* ------------------------------------------------------------------ */
/* Device discovery                                                    */
/* ------------------------------------------------------------------ */

static bool test_bit(const unsigned long *bits, unsigned int bit)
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

static int open_input_devices(bool sensors_on)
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
/* Sensor source (evdev worker -> SDL sensor API)                      */
/* ------------------------------------------------------------------ */

/* SDL_EVENT_SENSOR_UPDATE enable flag mirrored for the worker (main
 * thread writes via SDLOP_SetSensorEventsEnabled in SDL_sensor.c; the
 * worker reads SDLOP_SensorEventsEnabled() relaxed - a stale value only
 * drops or spills one ring marker, never a callback). */
typedef struct SDLop_SensorCallbackSet
{
    struct SDLop_SensorCallbackSet *previous; /* RCU: reclaimed only after worker join */
    int count;
    struct
    {
        SDL_SensorID id; /* 0 = all sensors */
        SDLop_SensorCallback cb;
        void *userdata;
    } entries[4];
} SDLop_SensorCallbackSet;

/* Dedicated mutex: unlike raw.cb_mutex this outlives worker (re)starts and
 * failed cold opens, so registering a sensor callback is always safe. */
static pthread_mutex_t sdlop_sensor_cb_mutex = PTHREAD_MUTEX_INITIALIZER;
static SDLop_SensorCallbackSet * _Atomic sdlop_sensor_callbacks;
/* Snapshots retired by sensor quit. They stay alive (and never fire again)
 * until SDLOP_SensorCallbacksQuit() runs after the worker has joined. */
static SDLop_SensorCallbackSet *sdlop_sensor_retired;
static _Atomic bool sdlop_sensor_callbacks_enabled = true;

static void sdlop_sensor_dispatch(const SDLOP_RawDevice *dev)
{
    if (!atomic_load_explicit(&sdlop_sensor_callbacks_enabled, memory_order_relaxed)) {
        return;
    }
    int n = dev->sensor_axis_count > 6 ? 6 : dev->sensor_axis_count;
    SDLop_SensorCallbackSet *set = atomic_load_explicit(&sdlop_sensor_callbacks, memory_order_acquire);
    if (!set || set->count == 0) {
        return;
    }
    SDL_SensorID instance_id = atomic_load_explicit(&dev->sensor_instance_id, memory_order_relaxed);
    for (int i = 0; i < set->count; ++i) {
        if (set->entries[i].id == 0 || set->entries[i].id == instance_id) {
            set->entries[i].cb(instance_id, dev->sensor_type, dev->sensor_data, n,
                               dev->sensor_timestamp_ns, set->entries[i].userdata);
        }
    }
}

static bool raw_input_init(bool sensors_on);
#ifdef SDLOP_THREADS_BACKEND
static bool spawn_device_thread(int index);
static void device_snapshot(SDLOP_RawDevice *dev);
#endif

static void sdlop_sensor_record(SDLOP_RawDevice *dev, const struct input_event *ie)
{
    if (ie->type == EV_ABS) {
        /* sensor_axes is numbered from the sensor type's first evdev axis
         * (ABS_X for accel, ABS_RX for gyro), so both types report their
         * readings in data[0..2]. */
        int axis = ie->code - dev->sensor_axis_base;
        if (axis >= 0 && axis < 3 && (dev->sensor_axes & (1 << axis))) {
            dev->sensor_accum[axis] = (float)ie->value;
        }
        return;
    }
    if (ie->type != EV_SYN || ie->code != SYN_REPORT) {
        return;
    }
    int n = dev->sensor_axis_count > 6 ? 6 : dev->sensor_axis_count;
    for (int i = 0; i < n; ++i) {
        dev->sensor_data[i] = dev->sensor_accum[i];
    }
    Uint64 sec = (Uint64)ie->input_event_sec;
    Uint64 usec = (Uint64)ie->input_event_usec;
    dev->sensor_timestamp_ns = sec * 1000000000ull + usec * 1000ull;

    /* 1. user callbacks on this thread - the read thread, lowest latency. */
    sdlop_sensor_dispatch(dev);

    /* 2. SDL event path: one cheap marker into the existing ring (the same
     * release store every raw record already uses). Main thread converts. */
    if (SDLOP_SensorEventsEnabled()) {
        SDLop_RawEvent ev2;
        ev2.device = dev->index;
        ev2.type = SDLOP_EV_SENSOR;
        ev2.code = 0;
        ev2.value = 0;
        ev2.timestamp_ns = dev->sensor_timestamp_ns;
        SDLOP_PUBLISH_LOCK();
        SDLOP_RingPush(&raw.sdl_ring, &ev2);
        SDLOP_RingPush(&raw.poll_ring, &ev2);
#ifdef SDLOP_THREADS_BACKEND
        atomic_fetch_add_explicit(&raw.event_count, 1, memory_order_relaxed);
#else
        atomic_store_explicit(&raw.event_count,
                              atomic_load_explicit(&raw.event_count, memory_order_relaxed) + 1,
                              memory_order_relaxed);
#endif
        SDLOP_PUBLISH_UNLOCK();
    }
}

/* Main thread: convert a worker sensor marker into SDL_Sensor data + event.
 * The worker owns dev->sensor_data (published through the ring acquire);
 * the SDL_Sensor list is main-thread only. */
static void sdlop_pump_sensor(const SDLop_RawEvent *ev)
{
    if (ev->device >= (Uint32)raw.num_devices) {
        return;
    }
    SDLOP_RawDevice *dev = &raw.devices[ev->device];
    if (!atomic_load_explicit(&dev->is_sensor, memory_order_acquire)) {
        return;
    }
    SDL_Sensor *sensor = SDLOP_FindSensorByDeviceIndex((int)ev->device);
    if (sensor) {
        int n = dev->sensor_axis_count > 6 ? 6 : dev->sensor_axis_count;
        /* SDLOP_SendSensorUpdate() converts the absolute monotonic timestamp
         * once, into SDL ticks-nanoseconds (same as the other event senders).
         * Passing an already-converted delta here would convert it twice and
         * leave every sensor event with timestamp 0. */
        SDLOP_SendSensorUpdate(ev->timestamp_ns, sensor, ev->timestamp_ns,
                               dev->sensor_data, n);
    }
}

/* Main thread: describe the worker's sensor devices for the SDL_Sensor list. */
/* Only slots with an assigned instance ID are part of the public sensor
 * list. A quit clears the IDs, so a GetSensors() call before the next init
 * must not hand out 0 (which also trips SDL_GetSensors' assert). */
static bool sdlop_sensor_enumerable(const SDLOP_RawDevice *dev)
{
    return atomic_load_explicit(&dev->is_sensor, memory_order_acquire) &&
           atomic_load_explicit(&dev->sensor_instance_id, memory_order_relaxed) != 0;
}

int SDLOP_EvdevSensorCount(void)
{
    int count = 0;
    for (int i = 0; i < raw.num_devices; ++i) {
        if (sdlop_sensor_enumerable(&raw.devices[i])) {
            count++;
        }
    }
    return count;
}

static SDLOP_RawDevice *sdlop_sensor_device(int device_index)
{
    int seen = 0;
    for (int i = 0; i < raw.num_devices; ++i) {
        if (sdlop_sensor_enumerable(&raw.devices[i])) {
            if (seen == device_index) {
                return &raw.devices[i];
            }
            seen++;
        }
    }
    return NULL;
}

const char *SDLOP_EvdevSensorName(int device_index)
{
    SDLOP_RawDevice *dev = sdlop_sensor_device(device_index);
    return dev ? dev->sensor_name : NULL;
}

SDL_SensorType SDLOP_EvdevSensorType(int device_index)
{
    SDLOP_RawDevice *dev = sdlop_sensor_device(device_index);
    return dev ? dev->sensor_type : SDL_SENSOR_INVALID;
}

int SDLOP_EvdevSensorNonPortableType(int device_index)
{
    SDLOP_RawDevice *dev = sdlop_sensor_device(device_index);
    return dev ? dev->sensor_non_portable : -1;
}

SDL_SensorID SDLOP_EvdevSensorInstanceID(int device_index)
{
    SDLOP_RawDevice *dev = sdlop_sensor_device(device_index);
    return dev ? atomic_load_explicit(&dev->sensor_instance_id, memory_order_relaxed) : 0;
}

/* Map a driver sensor index to the worker's raw device slot. SDL_OpenSensor()
 * passes the driver index to driver->Open(); the SDL sensor list, however, is
 * keyed by the raw slot (see SDLOP_AddSensor), so a sensor created on open
 * needs the same mapping. */
int SDLOP_EvdevSensorDeviceIndex(int device_index)
{
    SDLOP_RawDevice *dev = sdlop_sensor_device(device_index);
    return dev ? (int)dev->index : -1;
}

#ifdef __ANDROID__
/* Android-only: does the evdev worker currently have a real accelerometer
 * (root-readable /dev/input, see raw_input_wanted()'s sensors_on carve-out)?
 * Used by SDL_ANDROID_SensorDriver (SDL_sensor.c) to prefer this real data
 * over the SensorManager JNI bridge, and to avoid reporting the same
 * physical accelerometer twice. Re-evaluated on every call (not cached),
 * so a rescan that finds a real accelerometer later (e.g. the app gains
 * root mid-session) switches the preference live, not just at startup. */
bool SDLOP_EvdevHasAccelerometer(void)
{
    for (int i = 0; i < raw.num_devices; ++i) {
        if (sdlop_sensor_enumerable(&raw.devices[i]) && raw.devices[i].sensor_type == SDL_SENSOR_ACCEL) {
            return true;
        }
    }
    return false;
}
#endif

/* Ask the worker to re-scan while it is running. Handing the whole open
 * path to the worker keeps the device array single-threaded; the release /
 * acquire handshake also publishes every new slot before main enumerates it. */
void SDLOP_RawInputAddSensors(void)
{
    if (!raw.running) {
        return;
    }
#ifdef SDLOP_THREADS_BACKEND
    /* No worker to delegate to: main owns the device array here, and each
     * device thread only touches its own slot. */
    int before = raw.num_devices;
    open_input_devices(true);
    for (int i = before; i < raw.num_devices; ++i) {
        if (!spawn_device_thread(i)) {
            SDL_SetError("Could not start device input thread");
            return;
        }
    }
    return;
#endif
    atomic_store_explicit(&raw.sensor_rescan_request, true, memory_order_relaxed);
    uint64_t token = SDLOP_CONTROL_RESCAN;
    ssize_t result;
    do {
        result = write(raw.control_fd, &token, sizeof(token));
    } while (result < 0 && errno == EINTR);
    if (result != (ssize_t)sizeof(token)) {
        atomic_store_explicit(&raw.sensor_rescan_request, false, memory_order_relaxed);
        SDL_SetError("sensor re-scan request failed");
        return;
    }
    Uint64 deadline = SDLOP_MonotonicNS() + 200000000ull; /* 200 ms */
    while (atomic_load_explicit(&raw.sensor_rescan_request, memory_order_acquire)) {
        if (SDLOP_MonotonicNS() > deadline) {
            atomic_store_explicit(&raw.sensor_rescan_request, false, memory_order_relaxed);
            SDL_SetError("sensor re-scan timed out");
            return;
        }
        sched_yield();
    }
}

/* Main thread. Open sensor devices in the worker (start it if it is not
 * running yet - a headless SDL_INIT_SENSOR works) and build the SDL_Sensor
 * list from what the worker owns. Never fails for lack of /dev/input: that
 * just means no sensors, like SDL3's dummy backend on Linux. */
void SDLOP_EvdevSensorsInit(void)
{
    if (!raw.running) {
        if (!raw_input_init(true)) {
            /* no readable /dev/input (or no keyboard+pointer for winsys
             * policy): sensors are simply absent, not an init failure */
            SDL_ClearError();
        }
    } else if (!raw.sensors_on) {
        SDLOP_RawInputAddSensors();
    }
    raw.sensors_on = true;
    atomic_store_explicit(&sdlop_sensor_callbacks_enabled, true, memory_order_release);
    for (int i = 0; i < raw.num_devices; ++i) {
        SDLOP_RawDevice *dev = &raw.devices[i];
        if (atomic_load_explicit(&dev->is_sensor, memory_order_acquire) &&
            atomic_load_explicit(&dev->sensor_instance_id, memory_order_relaxed) == 0) {
            SDL_SensorID id = SDLOP_AddSensor(dev->sensor_name ? dev->sensor_name : "evdev sensor",
                                             dev->sensor_type, dev->sensor_non_portable, i);
            atomic_store_explicit(&dev->sensor_instance_id, id, memory_order_relaxed);
        }
    }
}

void SDLOP_EvdevSensorsQuit(void)
{
    /* Stop callbacks immediately and move every snapshot to the retired
     * list. The objects stay alive (the worker may be inside
     * sdlop_sensor_dispatch()); they are reclaimed by
     * SDLOP_SensorCallbacksQuit() after the worker has joined. */
    atomic_store_explicit(&sdlop_sensor_callbacks_enabled, false, memory_order_release);
    pthread_mutex_lock(&sdlop_sensor_cb_mutex);
    SDLop_SensorCallbackSet *set = atomic_exchange_explicit(&sdlop_sensor_callbacks, NULL, memory_order_relaxed);
    while (set) {
        SDLop_SensorCallbackSet *previous = set->previous;
        set->previous = sdlop_sensor_retired;
        sdlop_sensor_retired = set;
        set = previous;
    }
    pthread_mutex_unlock(&sdlop_sensor_cb_mutex);
    for (int i = 0; i < raw.num_devices; ++i) {
        atomic_store_explicit(&raw.devices[i].sensor_instance_id, 0, memory_order_relaxed);
    }
    /* The next sensor init must re-arm classification (and, if the worker is
     * still running for video, trigger a re-scan). Leaving this set would let
     * a later video-only init silently keep the sensor source alive. */
    raw.sensors_on = false;
}

void SDLOP_SensorCallbacksQuit(void)
{
    pthread_mutex_lock(&sdlop_sensor_cb_mutex);
    SDLop_SensorCallbackSet *set = atomic_load_explicit(&sdlop_sensor_callbacks, memory_order_relaxed);
    while (set) {
        SDLop_SensorCallbackSet *previous = set->previous;
        SDL_free(set);
        set = previous;
    }
    atomic_store_explicit(&sdlop_sensor_callbacks, NULL, memory_order_relaxed);
    set = sdlop_sensor_retired;
    sdlop_sensor_retired = NULL;
    while (set) {
        SDLop_SensorCallbackSet *previous = set->previous;
        SDL_free(set);
        set = previous;
    }
    pthread_mutex_unlock(&sdlop_sensor_cb_mutex);
}


/* ------------------------------------------------------------------ */
/* Worker thread                                                       */
/* ------------------------------------------------------------------ */

static void dispatch_callbacks(const SDLop_RawEvent *event)
{
    SDLOP_CallbackSet *set = atomic_load_explicit(&raw.callbacks, memory_order_acquire);
    if (!set || set->count == 0) {
        return;
    }
    for (int i = 0; i < set->count; i++) {
        set->entries[i].cb(event, set->entries[i].userdata);
    }
}

/* Cold error path only: never change native publication/callback behavior.
 * Keep descriptors alive until join, so the main thread never races close/reuse. */
static void retire_device(SDLOP_RawDevice *dev)
{
    if (dev->fd < 0 || dev->dead_fd) { return; }
#ifndef SDLOP_THREADS_BACKEND
    (void)epoll_ctl(raw.epoll_fd, EPOLL_CTL_DEL, dev->fd, NULL);
#endif
    dev->dead_fd = true;
    atomic_store_explicit(&dev->disconnected, true, memory_order_release);
}

/* Publish one already-read batch. Shared by the epoll worker and by the
 * optional per-device blocking-read threads. */
static void process_batch(SDLOP_RawDevice *dev, const struct input_event *batch, int count,
                          Uint64 mono_now, Uint64 rt_offset_ns, uint64_t *event_count)
{
#ifdef SDLOP_THREADS_BACKEND
    (void)event_count; /* readers use the shared atomic counter */
#endif
    /* UINT64_MAX disables guessing without adding a clock-mode branch to each
     * event. Clock negotiation is per device. */
    const Uint64 device_rt_offset = dev->clock_monotonic ? UINT64_MAX : rt_offset_ns;
    for (int j = 0; j < count; ++j) {
        const struct input_event *ie = &batch[j];
        if (ie->type == EV_MSC && ie->code == MSC_SCAN) {
            continue; /* redundant */
        }
        /* Sensor devices are handled entirely on the read thread. */
        if (SDLOP_PREDICT_FALSE(atomic_load_explicit(&dev->is_sensor, memory_order_acquire))) {
            sdlop_sensor_record(dev, ie);
            continue;
        }
        SDLop_RawEvent ev2;
        ev2.device = dev->index;
        ev2.type = ie->type;
        ev2.code = ie->code;
        ev2.value = ie->value;
        ev2.timestamp_ns = (Uint64)ie->input_event_sec * 1000000000ull + (Uint64)ie->input_event_usec * 1000ull;
        if (ev2.timestamp_ns > mono_now + 2000000000ull && ev2.timestamp_ns > device_rt_offset) {
            ev2.timestamp_ns -= device_rt_offset; /* realtime-stamped source */
        }

        SDLOP_PUBLISH_LOCK();
        SDLOP_RingPush(&raw.sdl_ring, &ev2);
        SDLOP_RingPush(&raw.poll_ring, &ev2);
        SDLOP_PUBLISH_UNLOCK();
        dispatch_callbacks(&ev2);
#ifdef SDLOP_THREADS_BACKEND
        atomic_fetch_add_explicit(&raw.event_count, 1, memory_order_relaxed);
#else
        atomic_store_explicit(&raw.event_count, ++(*event_count), memory_order_relaxed);
#endif
    }
}

#ifndef SDLOP_THREADS_BACKEND
/* max_reads bounds a permanently readable source so it cannot starve other
 * devices or shutdown. */
static bool drain_device_events(SDLOP_RawDevice *dev, struct input_event *batch,
                                Uint64 mono_now, Uint64 rt_offset_ns, int max_reads)
{
    uint64_t event_count = 0;
#ifndef SDLOP_THREADS_BACKEND
    /* The single worker is the only writer until it joins, so it keeps the
     * counter in a register instead of doing RMW atomics per event. */
    event_count = atomic_load_explicit(&raw.event_count, memory_order_relaxed);
#endif
    for (int reads = 0; reads < max_reads; ++reads) {
        ssize_t got = read(dev->fd, batch, SDLOP_MAX_EVENTS_PER_READ * sizeof(*batch));
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            bool empty = got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
            if (!empty) { retire_device(dev); }
            return empty;
        }
        int count = (int)(got / (ssize_t)sizeof(struct input_event));
        process_batch(dev, batch, count, mono_now, rt_offset_ns, &event_count);
    }
    return false;
}
#endif /* !SDLOP_THREADS_BACKEND */

#ifndef SDLOP_THREADS_BACKEND
static void *worker_main(void *arg)
{
    (void)arg;

    /* The KMSDRM driver consumes its VT-switch signals via signalfd; block
     * them here as well so they are never delivered to (or default-acted on
     * by) this thread. They are published via sdlop.vt_signals before this
     * thread starts (video init runs before raw-input init). */
    if (sdlop.vt_signals[0] > 0 || sdlop.vt_signals[1] > 0) {
        sigset_t vt_mask;
        sigemptyset(&vt_mask);
        if (sdlop.vt_signals[0] > 0) {
            sigaddset(&vt_mask, sdlop.vt_signals[0]);
        }
        if (sdlop.vt_signals[1] > 0) {
            sigaddset(&vt_mask, sdlop.vt_signals[1]);
        }
        pthread_sigmask(SIG_BLOCK, &vt_mask, NULL);
    }
    struct epoll_event evs[SDLOP_MAX_EPOLL_EVENTS];
    struct input_event batch[SDLOP_MAX_EVENTS_PER_READ];

    /* Fallback for devices that rejected EVIOCSCLOCKID: preserve the old
     * realtime -> monotonic heuristic. Successfully negotiated devices
     * bypass it entirely. The offset is sampled only at worker startup. */
    Uint64 rt_offset_ns = 0;
    {
        struct timespec mono, real;
        clock_gettime(CLOCK_MONOTONIC, &mono);
        clock_gettime(CLOCK_REALTIME, &real);
        Uint64 m = (Uint64)mono.tv_sec * 1000000000ull + (Uint64)mono.tv_nsec;
        Uint64 r = (Uint64)real.tv_sec * 1000000000ull + (Uint64)real.tv_nsec;
        rt_offset_ns = r - m;
    }

    uint64_t published_sdl_dropped = 0, published_poll_dropped = 0;
    while (raw.running) {
        int n = epoll_wait(raw.epoll_fd, evs, SDLOP_MAX_EPOLL_EVENTS, -1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        /* Only this thread writes head. Comparing publication snapshots
         * detects a successful push even if the consumer empties the ring
         * mid-batch. No extra operations on the per-event publication path. */
        uint64_t sdl_head_before = atomic_load_explicit(&raw.sdl_ring.head, memory_order_relaxed);
        bool quit_requested = false, recovered = false;
        Uint64 mono_now = SDLOP_MonotonicNS();
        for (int i = 0; i < n; i++) {
            if (evs[i].data.u32 == 0xFFFFFFFFu) {
                uint64_t control;
                ssize_t result;
                do {
                    result = read(raw.control_fd, &control, sizeof(control));
                } while (result < 0 && errno == EINTR);
                if (!raw.running) {
                    quit_requested = true;
                    break;
                }
                if (control == SDLOP_CONTROL_RESCAN) {
                    /* Worker-owned re-scan: main must not touch the device
                     * array while this thread can read it. */
                    (void)open_input_devices(true);
                    atomic_store_explicit(&raw.sensor_rescan_request, false, memory_order_release);
                }
                continue;
            }
            if (evs[i].data.u32 == 0xFFFFFFFEu) {
                /* evdev hotplug (inotify on /dev/input): drain the events and
                 * additive re-scan for newly appeared devices. */
                char inbuf[4096] __attribute__((aligned(8)));
                while (read(raw.hotplug_fd, inbuf, sizeof(inbuf)) > 0) { }
                (void)open_input_devices(raw.sensors_on);
                recovered = true;
                continue;
            }
            SDLOP_RawDevice *dev = &raw.devices[evs[i].data.u32];
            if (!dev->dead_fd) {
                bool drained = drain_device_events(dev, batch, mono_now, rt_offset_ns, SDLOP_MAX_READS_PER_DEVICE);
                if (drained && (evs[i].events & (EPOLLHUP | EPOLLERR))) { retire_device(dev); }
                recovered |= dev->dead_fd; /* wake even when no native record arrived */
            }
        }
        unsigned int requests = atomic_load_explicit(&raw.resync_requests, memory_order_acquire);
        if (requests && !quit_requested && raw.running) {
            requests = atomic_exchange_explicit(&raw.resync_requests, 0, memory_order_acquire);
            for (int i = 0; i < raw.num_devices; i++) {
                if (!(requests & (1u << i))) {
                    continue;
                }
                SDLOP_RawDevice *dev = &raw.devices[i];
                if (dev->dead_fd) { continue; } /* main handles terminal state */
                bool drained = drain_device_events(dev, batch, SDLOP_MonotonicNS(), rt_offset_ns, SDLOP_MAX_READS_PER_DEVICE);
                if (dev->dead_fd) { recovered = true; continue; }
                memset(dev->snapshot_keys, 0, sizeof(dev->snapshot_keys));
                int result = -1;
                if (drained) {
                    do {
                        result = ioctl(dev->fd, EVIOCGKEY(sizeof(dev->snapshot_keys)), dev->snapshot_keys);
                    } while (result < 0 && errno == EINTR);
                }
                if (result >= 0 && dev->has_abs) {
                    for (int axis = 0; axis < 2; axis++) {
                        int queried;
                        do {
                            queried = ioctl(dev->fd, EVIOCGABS(ABS_X + axis), &dev->snapshot_abs[axis]);
                        } while (queried < 0 && errno == EINTR);
                        if (queried < 0 || dev->snapshot_abs[axis].maximum <= dev->snapshot_abs[axis].minimum) {
                            result = -1;
                        }
                    }
                }
                dev->snapshot_ok = result >= 0;
                dev->snapshot_boundary = atomic_load_explicit(&raw.sdl_ring.head, memory_order_relaxed);
                dev->snapshot_dropped = atomic_load_explicit(&raw.sdl_ring.dropped, memory_order_relaxed);
                atomic_store_explicit(&dev->snapshot_ready, true, memory_order_release);
                recovered = true;
            }
        }
        /* Publish only changed counters at batch boundaries. Unconditional
         * zero stores would invalidate the consumer's cache on every pump. */
        if (atomic_load_explicit(&raw.sdl_ring.dropped, memory_order_relaxed) != published_sdl_dropped) {
            published_sdl_dropped = atomic_load_explicit(&raw.sdl_ring.dropped, memory_order_relaxed);
            atomic_store_explicit(&raw.sdl_dropped, published_sdl_dropped, memory_order_release);
        }
        if (atomic_load_explicit(&raw.poll_ring.dropped, memory_order_relaxed) != published_poll_dropped) {
            published_poll_dropped = atomic_load_explicit(&raw.poll_ring.dropped, memory_order_relaxed);
            atomic_store_explicit(&raw.poll_dropped, published_poll_dropped, memory_order_relaxed);
        }
        if (((atomic_load_explicit(&raw.sdl_ring.head, memory_order_relaxed) != sdl_head_before &&
              !SDLOP_RingEmpty(&raw.sdl_ring)) || recovered) && sdlop.wake_fd >= 0) {
            /* Notify after successful publication regardless of the INITIAL
             * empty state. If already empty now, the consumer has consumed
             * all published records and has no pending raw work to wake for.
             * This avoids unnecessary syscalls while actively polling.
             * EAGAIN means the eventfd is already readable; retry EINTR. */
            uint64_t one = 1;
            ssize_t result;
            do {
                result = write(sdlop.wake_fd, &one, sizeof(one));
            } while (result < 0 && errno == EINTR);
        }
        if (quit_requested || !raw.running) {
            break;
        }
    }
    return NULL;
}
#else /* SDLOP_THREADS_BACKEND */

/* Optional backend: one thread per device doing a plain blocking read() -
 * no epoll, no poll, no per-device wake fd. Shutdown is owned by a supervisor
 * thread that cancels the readers; snapshot queries run on the main thread,
 * so readers never need interruption for control traffic. Only ring
 * publication is serialized across readers. */
static void device_snapshot(SDLOP_RawDevice *dev)
{
    if (dev->dead_fd) { return; }
    memset(dev->snapshot_keys, 0, sizeof(dev->snapshot_keys));
    int result = -1;
    do {
        result = ioctl(dev->fd, EVIOCGKEY(sizeof(dev->snapshot_keys)), dev->snapshot_keys);
    } while (result < 0 && errno == EINTR);
    if (result >= 0 && dev->has_abs) {
        for (int axis = 0; axis < 2; ++axis) {
            int queried;
            do {
                queried = ioctl(dev->fd, EVIOCGABS(ABS_X + axis), &dev->snapshot_abs[axis]);
            } while (queried < 0 && errno == EINTR);
            if (queried < 0 || dev->snapshot_abs[axis].maximum <= dev->snapshot_abs[axis].minimum) {
                result = -1;
            }
        }
    }
    dev->snapshot_ok = result >= 0;
    dev->snapshot_boundary = atomic_load_explicit(&raw.sdl_ring.head, memory_order_relaxed);
    dev->snapshot_dropped = atomic_load_explicit(&raw.sdl_ring.dropped, memory_order_relaxed);
    atomic_store_explicit(&dev->snapshot_ready, true, memory_order_release);
    atomic_fetch_and_explicit(&raw.resync_requests, ~(1u << dev->index), memory_order_relaxed);
    if (sdlop.wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t r;
        do { r = write(sdlop.wake_fd, &one, sizeof(one)); } while (r < 0 && errno == EINTR);
    }
}

static void *device_thread_main(void *arg)
{
    int index = (int)(intptr_t)arg;
    SDLOP_RawDevice *dev = &raw.devices[index];
    struct input_event batch[SDLOP_MAX_EVENTS_PER_READ];
    uint64_t published_sdl_dropped = 0, published_poll_dropped = 0;
    uint64_t unused_count = 0;

    if (sdlop.vt_signals[0] > 0 || sdlop.vt_signals[1] > 0) {
        sigset_t vt_mask;
        sigemptyset(&vt_mask);
        if (sdlop.vt_signals[0] > 0) sigaddset(&vt_mask, sdlop.vt_signals[0]);
        if (sdlop.vt_signals[1] > 0) sigaddset(&vt_mask, sdlop.vt_signals[1]);
        pthread_sigmask(SIG_BLOCK, &vt_mask, NULL);
    }

    while (atomic_load_explicit(&raw.running, memory_order_acquire)) {
        ssize_t got;
        /* Cancellation is enabled only while blocked in read(): the
         * supervisor can always stop us, but no publication is interrupted. */
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
        got = read(dev->fd, batch, sizeof(batch));
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            retire_device(dev);
            break;
        }
        int count = (int)(got / (ssize_t)sizeof(struct input_event));
        process_batch(dev, batch, count, SDLOP_MonotonicNS(), raw.rt_offset_ns, &unused_count);

        if (atomic_load_explicit(&raw.sdl_ring.dropped, memory_order_relaxed) != published_sdl_dropped) {
            published_sdl_dropped = atomic_load_explicit(&raw.sdl_ring.dropped, memory_order_relaxed);
            atomic_store_explicit(&raw.sdl_dropped, published_sdl_dropped, memory_order_release);
        }
        if (atomic_load_explicit(&raw.poll_ring.dropped, memory_order_relaxed) != published_poll_dropped) {
            published_poll_dropped = atomic_load_explicit(&raw.poll_ring.dropped, memory_order_relaxed);
            atomic_store_explicit(&raw.poll_dropped, published_poll_dropped, memory_order_relaxed);
        }
        if (sdlop.wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t r;
            do { r = write(sdlop.wake_fd, &one, sizeof(one)); } while (r < 0 && errno == EINTR);
        }
    }
    return NULL;
}

/* Waits for the shutdown token, then cancels and joins every reader. Keeps
 * control traffic out of the blocking-read threads entirely. */
static void *supervisor_main(void *arg)
{
    (void)arg;
    uint64_t token;
    ssize_t r;
    do { r = read(raw.supervisor_fd, &token, sizeof(token)); } while (r < 0 && errno == EINTR);
    for (int i = 0; i < raw.num_devices; ++i) {
        if (raw.devices[i].thread_started) pthread_cancel(raw.devices[i].thread);
    }
    for (int i = 0; i < raw.num_devices; ++i) {
        if (raw.devices[i].thread_started) {
            pthread_join(raw.devices[i].thread, NULL);
            raw.devices[i].thread_started = false;
        }
    }
    return NULL;
}
#endif /* SDLOP_THREADS_BACKEND */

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
static bool raw_input_wanted(bool winsys, bool sensors_on)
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

static bool raw_input_init(bool sensors_on)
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
/* Main-thread consumption                                             */
/* ------------------------------------------------------------------ */

static Uint8 mouse_button_from_btn(Uint16 code)
{
    switch (code) {
    case BTN_LEFT:
    case BTN_TOUCH:  return SDL_BUTTON_LEFT;
    case BTN_RIGHT:  return SDL_BUTTON_RIGHT;
    case BTN_MIDDLE: return SDL_BUTTON_MIDDLE;
    case BTN_SIDE:   return SDL_BUTTON_X1;
    case BTN_EXTRA:  return SDL_BUTTON_X2;
    default:         return 0;
    }
}

static bool raw_console_foreground(void)
{
    struct vt_stat state;
    unsigned int dev = 0;
    return chord.kb_owns_off && chord.vt_fd >= 0 &&
           ioctl(chord.vt_fd, TIOCGDEV, &dev) == 0 && major(dev) == 4 &&
           ioctl(chord.vt_fd, VT_GETSTATE, &state) == 0 && state.v_active == minor(dev);
}

/* Ctrl+Alt+Fn: the kernel's own VT switch chord, but the console keyboard is
   in K_OFF, so its events arrive here instead. Returns true when the event was
   the chord and must not surface as an SDL key event. */
static bool sdlop_vt_handle_chord(const SDLop_RawEvent *ev, bool allow_switch)
{
    if (!raw_console_foreground()) {
        return false;
    }
    unsigned int modifier = 0;
    switch (ev->code) {
    case KEY_LEFTCTRL:  modifier = 1; break;
    case KEY_RIGHTCTRL: modifier = 2; break;
    case KEY_LEFTALT:   modifier = 4; break;
    case KEY_RIGHTALT:  modifier = 8; break;
    default: break;
    }
    if (modifier) {
        if (ev->value) {
            chord.modifiers |= modifier;
        } else {
            chord.modifiers &= ~modifier;
        }
        return false;
    }
    if (chord.fn_swallowed == ev->code) {
        if (ev->value == 0) {
            chord.fn_swallowed = 0;
        }
        return true;
    }
    const int fn = (ev->code == KEY_F11) ? 11 : (ev->code == KEY_F12) ? 12 :
                   (ev->code >= KEY_F1 && ev->code <= KEY_F10) ? (int)ev->code - (int)KEY_F1 + 1 : 0;
    if (!allow_switch || !fn || !(chord.modifiers & 3) || !(chord.modifiers & 12) || ev->value != 1) {
        return false;
    }
    chord.fn_swallowed = ev->code;
    /* The kernel owns the switch protocol: we are in VT_PROCESS, so this
       request makes the kernel send the release signal to us and remember the
       target. The driver releases the console (master, mode, keyboard) and
       acknowledges; the switch then completes. */
    SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "SDLop raw input: Ctrl+Alt+F%d -> VT %d", fn, fn);
    if (ioctl(chord.vt_fd, VT_ACTIVATE, fn) != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                    "SDLop raw input: VT_ACTIVATE(%d) failed: %s", fn, strerror(errno));
    }
    return true;
}

/* Window-system mode: /dev/input sees every keystroke and mouse movement of
   the seat, whichever client they are meant for. Deliver only what the
   window system would have delivered to us, using its focus as the truth:
   keys while one of our windows has keyboard focus, pointer input while the
   pointer is over one of our windows (or relative mode holds it), neither
   while another client holds an active grab (screen locker, WM menu or
   move). Releases
   of keys/buttons we reported down always pass, so nothing sticks. */
static bool winsys_relative_active(void)
{
    return sdlop.relative_mode_window && sdlop.keyboard_focus == sdlop.relative_mode_window;
}

static bool winsys_pointer_focus(void)
{
    return !sdlop.pointer_grabbed_elsewhere && (sdlop.mouse_focus || winsys_relative_active());
}

static bool winsys_keyboard_focus(void)
{
    return sdlop.keyboard_focus && !sdlop.keyboard_grabbed_elsewhere;
}

void SDLOP_RawInputResetPointerFrame(void)
{
    for (int i = 0; i < raw.num_devices; i++) {
        raw.devices[i].hi_res_x = raw.devices[i].hi_res_y = 0;
    }
}

bool SDLOP_RawInputKeyboardAllowed(void)
{
    return !raw.running || raw.source_lost || (raw.winsys ? (!raw.fallback_pending && winsys_keyboard_focus()) : raw_console_foreground());
}

/* absolute pointers, per device (main thread) */
typedef struct
{
    int cur[2];  /* latest raw X/Y */
    int last[2]; /* raw X/Y of the last motion sent */
    bool has_cur[2];
    bool has_last;
    bool dirty;
} SDLOP_AbsState;
static SDLOP_AbsState abs_state[SDLOP_MAX_DEVICES];

/* union of all displays: what an absolute device spans on a desktop */
static void desktop_size(float *w, float *h)
{
    int n = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&n);
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int i = 0; ids && i < n; i++) {
        SDL_Rect r;
        if (SDL_GetDisplayBounds(ids[i], &r)) {
            if (i == 0 || r.x < x0) {
                x0 = r.x;
            }
            if (i == 0 || r.y < y0) {
                y0 = r.y;
            }
            if (i == 0 || r.x + r.w > x1) {
                x1 = r.x + r.w;
            }
            if (i == 0 || r.y + r.h > y1) {
                y1 = r.y + r.h;
            }
        }
    }
    SDL_free(ids);
    *w = x1 > x0 ? (float)(x1 - x0) : 1920.0f;
    *h = y1 > y0 ? (float)(y1 - y0) : 1080.0f;
}

static void abs_motion(const SDLOP_RawDevice *dev, Uint64 timestamp_ns, bool winsys)
{
    SDLOP_AbsState *st = &abs_state[dev->index];
    if (!st->dirty || !st->has_cur[0] || !st->has_cur[1]) {
        return;
    }
    st->dirty = false;
    const float nx = (float)(st->cur[0] - dev->abs_min[0]) / (float)dev->abs_range[0];
    const float ny = (float)(st->cur[1] - dev->abs_min[1]) / (float)dev->abs_range[1];
    SDL_Window *w = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.keyboard_focus;
    if (!winsys) {
        /* console: the window covers the display, like stock's mapping
         * onto the display mode */
        if (!w || w->w <= 0 || w->h <= 0) {
            return;
        }
        const float x = SDL_clamp(nx * (float)w->w, 0.0f, (float)(w->w - 1));
        const float y = SDL_clamp(ny * (float)w->h, 0.0f, (float)(w->h - 1));
        const float dx = sdlop.mouse_has_position ? x - sdlop.mouse_x : 0.0f;
        const float dy = sdlop.mouse_has_position ? y - sdlop.mouse_y : 0.0f;
        st->last[0] = st->cur[0];
        st->last[1] = st->cur[1];
        st->has_last = true;
        SDLOP_SendMouseMotion(x, y, dx, dy, timestamp_ns);
        return;
    }
    /* window system: the device spans the desktop and the window's place
     * on it is unknown (Wayland), so move by the device's motion scaled to
     * the desktop, anchored where the window system said the pointer
     * entered - like relative mice */
    const bool had_last = st->has_last;
    const int lx = st->last[0], ly = st->last[1];
    st->last[0] = st->cur[0];
    st->last[1] = st->cur[1];
    st->has_last = true;
    if (!had_last || (!winsys_pointer_focus() && !sdlop.mouse_buttons)) {
        return; /* first sample, or not over our window: just track */
    }
    float dw, dh;
    desktop_size(&dw, &dh);
    const float dx = (float)(st->cur[0] - lx) * dw / (float)dev->abs_range[0];
    const float dy = (float)(st->cur[1] - ly) * dh / (float)dev->abs_range[1];
    if (dx == 0.0f && dy == 0.0f) {
        return;
    }
    float x = SDLOP_NO_POS, y = SDLOP_NO_POS;
    if (w && !sdlop.relative_mode_window) {
        x = SDL_clamp(sdlop.mouse_x + dx, 0.0f, (float)(w->w - 1));
        y = SDL_clamp(sdlop.mouse_y + dy, 0.0f, (float)(w->h - 1));
    } else if (w) {
        x = sdlop.mouse_x + dx;
        y = sdlop.mouse_y + dy;
    }
    SDLOP_SendMouseMotion(x, y, dx, dy, timestamp_ns);
}

/* tests: a fake device entry (no fd) for SDLOP_RawInputTestFeed; only while
 * the worker isn't running. Returns its index or -1. */
int SDLOP_RawInputTestAddDevice(bool keyboard, bool pointer, bool absolute, int min_x, int max_x, int min_y, int max_y,
                                bool touch_is_left)
{
    if (raw.running || raw.num_devices >= SDLOP_MAX_DEVICES) {
        return -1;
    }
    SDLOP_RawDevice *dev = &raw.devices[raw.num_devices];
    memset(dev, 0, sizeof(*dev));
    dev->fd = -1;
    dev->index = (Uint32)raw.num_devices;
    dev->is_keyboard = keyboard;
    dev->is_pointer = pointer || absolute;
    dev->has_abs = absolute;
    dev->touch_is_left = touch_is_left;
    dev->abs_min[0] = min_x;
    dev->abs_max[0] = max_x;
    dev->abs_range[0] = max_x - min_x;
    dev->abs_min[1] = min_y;
    dev->abs_max[1] = max_y;
    dev->abs_range[1] = max_y - min_y;
    return (int)raw.num_devices++;
}

static void pump_event(const SDLop_RawEvent *ev, bool recovering);

static void pump_event(const SDLop_RawEvent *ev, bool recovering)
{
    SDLOP_RawDevice *dev = &raw.devices[ev->device];
    const bool winsys = raw.winsys;

    switch (ev->type) {
    case SDLop_EV_KEY: {
        if (mouse_button_from_btn(ev->code)) {
            Uint8 btn = mouse_button_from_btn(ev->code);
            abs_motion(dev, ev->timestamp_ns, winsys);
            if (winsys && !winsys_pointer_focus() &&
                !(ev->value == 0 && (sdlop.mouse_buttons & SDL_BUTTON_MASK(btn)))) {
                return;
            }
            SDLOP_SendMouseButton(ev->value != 0, btn, SDLOP_NO_POS, SDLOP_NO_POS, ev->timestamp_ns);
            return;
        }
        if (ev->code == BTN_TOUCH || ev->code == BTN_STYLUS || ev->code == BTN_STYLUS2) {
            /* pen tip / touch = left, barrel buttons = right / middle. A
             * touchscreen with no BTN_LEFT reports contact as BTN_TOUCH, and
             * that contact is its left button. */
            const Uint8 btn = ev->code == BTN_STYLUS ? SDL_BUTTON_RIGHT
                              : ev->code == BTN_STYLUS2 ? SDL_BUTTON_MIDDLE
                              : dev->touch_is_left ? SDL_BUTTON_LEFT : 0;
            if (!btn || ev->value == 2) {
                return;
            }
            abs_motion(dev, ev->timestamp_ns, winsys); /* act where the tip is */
            if (winsys && !winsys_pointer_focus() &&
                !(ev->value == 0 && (sdlop.mouse_buttons & SDL_BUTTON_MASK(btn)))) {
                return;
            }
            SDLOP_SendMouseButton(ev->value != 0, btn, SDLOP_NO_POS, SDLOP_NO_POS, ev->timestamp_ns);
            return;
        }
        if (ev->code > SDLOP_EVDEV_KEY_MAX) {
            return;
        }
        SDL_Scancode sc = (SDL_Scancode)sdlop_evdev_to_scancode[ev->code];
        if (winsys) {
            /* no VT chord here: the window system owns the console. Kernel
               autorepeat (value 2) is dropped: SDL's own repeat runs with the
               window system's delay/rate, as for native key events. */
            if (sc == SDL_SCANCODE_UNKNOWN || ev->value == 2 ||
                (!winsys_keyboard_focus() && !(ev->value == 0 && sdlop.keystate[sc]))) {
                return;
            }
            SDLOP_SendKeyboardKey(ev->value != 0, false, sc, ev->code, ev->timestamp_ns);
            return;
        }
        if (sdlop_vt_handle_chord(ev, !recovering)) {
            return;
        }
        if (raw_console_foreground() && sc != SDL_SCANCODE_UNKNOWN) {
            SDLOP_SendKeyboardKey(ev->value != 0, ev->value == 2, sc, ev->code, ev->timestamp_ns);
        }
        break;
    }
    case SDLop_EV_REL: {
        if (winsys && !winsys_pointer_focus() &&
            !((ev->code == SDLop_REL_X || ev->code == SDLop_REL_Y) && sdlop.mouse_buttons)) {
            break; /* not ours (a drag that started in our window keeps its motion) */
        }
        switch (ev->code) {
        case SDLop_REL_X:
        case SDLop_REL_Y: {
            float dx = (ev->code == SDLop_REL_X) ? (float)ev->value : 0.0f;
            float dy = (ev->code == SDLop_REL_Y) ? (float)ev->value : 0.0f;
            /* absolute position best-effort: accumulate into window space */
            float x = SDLOP_NO_POS, y = SDLOP_NO_POS;
            SDL_Window *w = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.keyboard_focus;
            if (w && !sdlop.relative_mode_window) {
                x = SDL_clamp(sdlop.mouse_x + dx, 0.0f, (float)(w->w - 1));
                y = SDL_clamp(sdlop.mouse_y + dy, 0.0f, (float)(w->h - 1));
            } else if (w) {
                x = sdlop.mouse_x + dx;
                y = sdlop.mouse_y + dy;
            }
            SDLOP_SendMouseMotion(x, y, dx, dy, ev->timestamp_ns);
            break;
        }
        case SDLop_REL_WHEEL:
            if (dev->wheel_highres_y) { break; }
            SDLOP_SendMouseWheel(0.0f, (float)ev->value, ev->timestamp_ns);
            break;
        case SDLop_REL_HWHEEL:
            if (dev->wheel_highres_x) { break; }
            SDLOP_SendMouseWheel((float)ev->value, 0.0f, ev->timestamp_ns);
            break;
        case SDLop_REL_WHEEL_HI_RES:
            if (dev->wheel_focus != (sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window)) {
                dev->hi_res_x = dev->hi_res_y = 0;
            }
            dev->wheel_focus = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window;
            dev->hi_res_y += (float)ev->value / 120.0f;
            break;
        case SDLop_REL_HWHEEL_HI_RES:
            if (dev->wheel_focus != (sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window)) {
                dev->hi_res_x = dev->hi_res_y = 0;
            }
            dev->wheel_focus = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window;
            dev->hi_res_x += (float)ev->value / 120.0f;
            break;
        default:
            break;
        }
        break;
    }
    case SDLop_EV_ABS:
        if (dev->has_abs && (ev->code == ABS_X || ev->code == ABS_Y)) {
            const int axis = ev->code - ABS_X;
            abs_state[dev->index].cur[axis] = ev->value;
            abs_state[dev->index].has_cur[axis] = true;
            abs_state[dev->index].dirty = true;
        }
        break;
    case SDLop_EV_SYN:
        if (ev->code == SDLop_SYN_REPORT) { abs_motion(dev, ev->timestamp_ns, winsys); }
        if (ev->code == SDLop_SYN_REPORT && (dev->hi_res_x != 0.0f || dev->hi_res_y != 0.0f)) {
            SDL_Window *focus = sdlop.mouse_focus ? sdlop.mouse_focus : sdlop.relative_mode_window;
            if (!winsys || (winsys_pointer_focus() && focus == dev->wheel_focus)) {
                SDLOP_SendMouseWheel(dev->hi_res_x, dev->hi_res_y, ev->timestamp_ns);
            }
            dev->hi_res_x = dev->hi_res_y = 0.0f;
        }
        break;
    default:
        break;
    }
}

/* SDL key/button state is the union of per-device states. Recovery of one
 * keyboard must not release a key still held on another keyboard. */
void SDLOP_RawInputTestFeed(const SDLop_RawEvent *ev, bool winsys)
{
    const bool saved = raw.winsys;
    raw.winsys = winsys;
    pump_event(ev, false);
    raw.winsys = saved;
}

static void pump_key(const SDLop_RawEvent *ev, bool recovering)
{
    if (ev->code > KEY_MAX) {
        return;
    }
    SDLOP_RawDevice *dev = &raw.devices[ev->device];
    bool was_down = test_bit(dev->keys, ev->code);
    if (ev->value == 2) {
        if (was_down) {
            pump_event(ev, recovering);
        }
        return;
    }
    bool down = ev->value != 0;
    if (was_down == down) {
        return; /* includes stale/duplicate transitions following a snapshot */
    }
    unsigned int word = ev->code / (8 * sizeof(unsigned long));
    unsigned long mask = 1ul << (ev->code % (8 * sizeof(unsigned long)));
    if (down) {
        dev->keys[word] |= mask;
    } else {
        dev->keys[word] &= ~mask;
    }
    SDL_Scancode sc = ev->code <= SDLOP_EVDEV_KEY_MAX ?
        (SDL_Scancode)sdlop_evdev_to_scancode[ev->code] : SDL_SCANCODE_UNKNOWN;
    Uint16 head = sc != SDL_SCANCODE_UNKNOWN ? raw.alias_head[sc] : 0;
    bool aliases = head && raw.alias_next[head - 1];
    for (int i = 0; i < raw.num_devices; i++) {
        bool held = (Uint32)i != ev->device && test_bit(raw.devices[i].keys, ev->code);
        if (mouse_button_from_btn(ev->code) == SDL_BUTTON_LEFT) {
            held |= (ev->code != BTN_LEFT || (Uint32)i != ev->device) && test_bit(raw.devices[i].keys, BTN_LEFT);
            held |= (ev->code != BTN_TOUCH || (Uint32)i != ev->device) && test_bit(raw.devices[i].keys, BTN_TOUCH);
        }
        if (aliases) {
            for (Uint16 link = head; link; link = raw.alias_next[link - 1]) {
                unsigned code = link - 1;
                if ((Uint32)i != ev->device || code != ev->code) {
                    held |= test_bit(raw.devices[i].keys, code);
                }
            }
        }
        if (held) {
            /* A prior physical press may have been focus-filtered. Do not
             * suppress a fresh focused press unless SDL saw a press too. */
            Uint8 button = mouse_button_from_btn(ev->code);
            bool delivered = button ? (sdlop.mouse_buttons & SDL_BUTTON_MASK(button)) != 0 :
                (ev->code <= SDLOP_EVDEV_KEY_MAX &&
                 sdlop.keystate[sdlop_evdev_to_scancode[ev->code]]);
            if (!down || delivered) {
                return;
            }
        }
    }
    if (aliases && !mouse_button_from_btn(ev->code)) {
        SDLop_RawEvent logical = *ev;
        if (down && !sdlop.keystate[sc]) { raw.delivered_code[sc] = ev->code; }
        if (!down) { logical.code = raw.delivered_code[sc]; }
        pump_event(&logical, recovering);
    } else {
        pump_event(ev, recovering);
    }
}

static void begin_sync(SDLOP_RawDevice *dev, bool wait_report)
{
    dev->syncing = true;
    dev->wait_report = wait_report;
    dev->sync_generation++;
    dev->sync_code = 0;
    dev->retry_ns = 0;
    dev->hi_res_x = dev->hi_res_y = 0.0f; /* damaged partial wheel frame */
    dev->abs_recovered = false;
    raw.have_sync = true;
    sdlop.repeat_active = false; /* don't repeat uncertain key state */
}

static void request_snapshot(SDLOP_RawDevice *dev)
{
    dev->request_generation = dev->sync_generation;
    dev->requested = true;
    dev->abs_recovered = false;
    atomic_store_explicit(&dev->snapshot_ready, false, memory_order_relaxed);
    atomic_fetch_or_explicit(&raw.resync_requests, 1u << dev->index, memory_order_release);
#ifdef SDLOP_THREADS_BACKEND
    /* Readers are blocked in read(); query kernel state on the main thread
     * instead of interrupting them. */
    device_snapshot(dev);
#else
    uint64_t one = 1;
    ssize_t result;
    do {
        result = write(raw.control_fd, &one, sizeof(one));
    } while (result < 0 && errno == EINTR);
#endif
}

/* Main-thread recovery slow path. The snapshot is immutable until the next
 * request. Consume all ring records preceding its publication boundary before
 * diffing it; do not replay stale queued key transitions after the diff. SDL
 * state recovery always completes; event delivery may be dropped under pressure. */
static void pump_recovery(void)
{
    bool any = false;
    uint64_t tail = atomic_load_explicit(&raw.sdl_ring.tail, memory_order_relaxed);
    for (int i = 0; i < raw.num_devices; i++) {
        SDLOP_RawDevice *dev = &raw.devices[i];
        if ((raw.fallback_pending || atomic_load_explicit(&dev->disconnected, memory_order_acquire)) &&
            !dev->removal_done) {
            dev->hi_res_x = dev->hi_res_y = 0;
            /* a slot being reused must not keep the old device's absolute
             * baseline, or the first sample of the new one makes a delta */
            SDL_zero(abs_state[dev->index]);
            for (unsigned code = 0; code <= KEY_MAX; code++) {
                if (!test_bit(dev->keys, code)) { continue; }
                SDLop_RawEvent up = { .device = dev->index, .type = EV_KEY, .code = (Uint16)code };
                pump_key(&up, true);
            }
            dev->removal_done = true;
            dev->syncing = dev->requested = false;
        }
        if (!dev->syncing || dev->removal_done) {
            continue;
        }
        if (dev->requested && atomic_load_explicit(&dev->snapshot_ready, memory_order_acquire)) {
            if (dev->request_generation != dev->sync_generation ||
                dev->snapshot_dropped < raw.observed_dropped || !dev->snapshot_ok) {
                /* Never turn a failed query into an all-keys-up snapshot.
                 * Retry failures at most every 100ms while pumping. */
                bool failed = !dev->snapshot_ok;
                dev->requested = false;
                atomic_store_explicit(&dev->snapshot_ready, false, memory_order_relaxed);
                dev->retry_ns = failed ? SDLOP_MonotonicNS() + 100000000ull : 0;
                dev->sync_code = 0;
            } else if (!dev->wait_report && (int64_t)(tail - dev->snapshot_boundary) >= 0) {
                if (dev->has_abs && !dev->abs_recovered) {
                    /* Restore the position the device actually has, in the
                     * model abs_motion reads (#10's abs_state), and drop the
                     * motion baseline: the deltas lost while SYN_DROPPED are
                     * unknown, so the next sample re-anchors rather than
                     * manufacturing one jump across the gap. */
                    SDLOP_AbsState *st = &abs_state[dev->index];
                    for (int axis = 0; axis < 2; axis++) {
                        dev->abs_min[axis] = dev->snapshot_abs[axis].minimum;
                        dev->abs_max[axis] = dev->snapshot_abs[axis].maximum;
                        /* abs_motion divides by this; keep it in step with the
                         * refreshed min/max and never let it be zero/negative. */
                        dev->abs_range[axis] = dev->abs_max[axis] - dev->abs_min[axis];
                        if (dev->abs_range[axis] <= 0) {
                            dev->abs_range[axis] = 1;
                        }
                        st->cur[axis] = dev->snapshot_abs[axis].value;
                        st->has_cur[axis] = true;
                    }
                    st->has_last = false;
                    st->dirty = true;
                    abs_motion(dev, 0, raw.winsys);
                    dev->abs_recovered = true;
                }
                while (dev->sync_code <= KEY_MAX) {
                    unsigned int code = dev->sync_code;
                    bool down = test_bit(dev->snapshot_keys, code);
                    if (down != test_bit(dev->keys, code)) {
                        SDLop_RawEvent ev = { .device = dev->index, .type = EV_KEY,
                                             .code = (Uint16)code, .value = down };
                        pump_key(&ev, true);
                    }
                    dev->sync_code++;
                }
                dev->requested = dev->syncing = false;
                atomic_store_explicit(&dev->snapshot_ready, false, memory_order_relaxed);
            }
        }
        if (dev->syncing) {
            any = true;
            if (!dev->wait_report && !dev->requested &&
                (!dev->retry_ns || SDLOP_MonotonicNS() >= dev->retry_ns)) {
                request_snapshot(dev);
            }
        }
    }
    raw.have_sync = any;
    if (raw.fallback_pending) {
        bool done = true;
        for (int i = 0; i < raw.num_devices; i++) { done &= raw.devices[i].removal_done; }
        if (done) {
            sdlop.repeat_active = false;
            raw.source_lost = true; /* enable seat keyboard+mouse only after ALL raw releases */
        }
    }
}

void SDLOP_RawInputPump(void)
{
    if (!raw.running) {
        return;
    }
    if (!raw.source_lost) {
        bool keyboard = false, pointer = false, removed = false;
        for (int i = 0; i < raw.num_devices; i++) {
            SDLOP_RawDevice *dev = &raw.devices[i];
            bool dead = atomic_load_explicit(&dev->disconnected, memory_order_acquire);
            removed |= dead && !dev->removal_done;
            keyboard |= !dead && dev->is_keyboard;
            pointer |= !dead && dev->is_pointer;
        }
        raw.have_keyboard = keyboard;
        raw.have_pointer = pointer;
        if (removed) {
            raw.have_sync = true;
            raw.fallback_pending |= raw.winsys && !(keyboard && pointer);
        }
    }
    uint64_t dropped = atomic_load_explicit(&raw.sdl_dropped, memory_order_acquire);
    if (dropped != raw.observed_dropped) {
        raw.observed_dropped = dropped;
        /* The missing records have no device identity in a full ring. Recover
         * every device, without modifying any already-published ring entry. */
        for (int i = 0; i < raw.num_devices; i++) {
            begin_sync(&raw.devices[i], false);
        }
    }
    SDLop_RawEvent ev;
    int n = 0;
    /* Always consume and translate native records. Input senders update SDL
     * state first, then drop notifications if the bounded queue lacks room. */
    for (;;) {
        if (raw.have_sync) {
            /* Acquire head BEFORE checking snapshot readiness. Any record
             * published after a snapshot boundary then also makes ready
             * visible before we decide whether to discard that record. Do
             * not pop a newer record if this head snapshot was empty. */
            uint64_t head = atomic_load_explicit(&raw.sdl_ring.head, memory_order_acquire);
            pump_recovery();
            if (atomic_load_explicit(&raw.sdl_ring.tail, memory_order_relaxed) == head) {
                break;
            }
        }
        if (!SDLOP_RingPop(&raw.sdl_ring, &ev)) {
            break;
        }
        SDLOP_RawDevice *dev = &raw.devices[ev.device];
        if (raw.fallback_pending || dev->removal_done) {
            /* Native callbacks/poll ring stay global; no SDL source mixing. */
        } else if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
            begin_sync(dev, true);
        } else if (ev.type == SDLOP_EV_SENSOR) {
            sdlop_pump_sensor(&ev);
        } else if (dev->syncing) {
            if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                dev->wait_report = false;
            }
        } else if (ev.type == EV_KEY) {
            pump_key(&ev, false);
        } else {
            pump_event(&ev, false);
        }
        if (++n >= SDLOP_SDL_RING_SIZE) {
            break;
        }
    }
    SDLOP_KeyboardProcessRepeats();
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
