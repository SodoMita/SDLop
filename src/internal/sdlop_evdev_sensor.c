/* SDLop - evdev sensor source (evdev worker -> SDL sensor API), split from sdlop_evdev.c (SDL3 layout). Zlib license, see LICENSE. */

#include "internal/sdlop_evdev_internal.h"

/* ------------------------------------------------------------------ */
/* Sensor source (evdev worker -> SDL sensor API)                      */
/* ------------------------------------------------------------------ */

/* SDL_EVENT_SENSOR_UPDATE enable flag mirrored for the worker (main
 * thread writes via SDLOP_SetSensorEventsEnabled in SDL_sensor.c; the
 * worker reads SDLOP_SensorEventsEnabled() relaxed - a stale value only
 * drops or spills one ring marker, never a callback). */

/* Dedicated mutex: unlike raw.cb_mutex this outlives worker (re)starts and
 * failed cold opens, so registering a sensor callback is always safe. */
 pthread_mutex_t sdlop_sensor_cb_mutex = PTHREAD_MUTEX_INITIALIZER;
 SDLop_SensorCallbackSet * _Atomic sdlop_sensor_callbacks;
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

 void sdlop_sensor_record(SDLOP_RawDevice *dev, const struct input_event *ie)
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
#ifdef SDLOP_THREADS_BACKEND
        /* Per-device lock-free SPSC rings: sole writer is this device thread. */
        SDLOP_RingPush(&dev->sdl_ring, &ev2);
        SDLOP_RingPush(&dev->poll_ring, &ev2);
        atomic_store_explicit(&dev->event_count,
                              atomic_load_explicit(&dev->event_count, memory_order_relaxed) + 1,
                              memory_order_relaxed);
#else
        SDLOP_RingPush(&sdlop_evdev_raw.sdl_ring, &ev2);
        SDLOP_RingPush(&sdlop_evdev_raw.poll_ring, &ev2);
        atomic_store_explicit(&sdlop_evdev_raw.event_count,
                              atomic_load_explicit(&sdlop_evdev_raw.event_count, memory_order_relaxed) + 1,
                              memory_order_relaxed);
#endif
    }
}

/* Main thread: convert a worker sensor marker into SDL_Sensor data + event.
 * The worker owns dev->sensor_data (published through the ring acquire);
 * the SDL_Sensor list is main-thread only. */
 void sdlop_pump_sensor(const SDLop_RawEvent *ev)
{
    if (ev->device >= (Uint32)sdlop_evdev_raw.num_devices) {
        return;
    }
    SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[ev->device];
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
    for (int i = 0; i < sdlop_evdev_raw.num_devices; ++i) {
        if (sdlop_sensor_enumerable(&sdlop_evdev_raw.devices[i])) {
            count++;
        }
    }
    return count;
}

static SDLOP_RawDevice *sdlop_sensor_device(int device_index)
{
    int seen = 0;
    for (int i = 0; i < sdlop_evdev_raw.num_devices; ++i) {
        if (sdlop_sensor_enumerable(&sdlop_evdev_raw.devices[i])) {
            if (seen == device_index) {
                return &sdlop_evdev_raw.devices[i];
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
 * (root-readable /dev/input, see sdlop_evdev_raw_input_wanted()'s sensors_on carve-out)?
 * Used by SDL_ANDROID_SensorDriver (SDL_sensor.c) to prefer this real data
 * over the SensorManager JNI bridge, and to avoid reporting the same
 * physical accelerometer twice. Re-evaluated on every call (not cached),
 * so a rescan that finds a real accelerometer later (e.g. the app gains
 * root mid-session) switches the preference live, not just at startup. */
bool SDLOP_EvdevHasAccelerometer(void)
{
    for (int i = 0; i < sdlop_evdev_raw.num_devices; ++i) {
        if (sdlop_sensor_enumerable(&sdlop_evdev_raw.devices[i]) && sdlop_evdev_raw.devices[i].sensor_type == SDL_SENSOR_ACCEL) {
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
    if (!sdlop_evdev_raw.running) {
        return;
    }
#ifdef SDLOP_THREADS_BACKEND
    /* No worker to delegate to: main owns the device array here, and each
     * device thread only touches its own slot. */
    int before = sdlop_evdev_raw.num_devices;
    sdlop_evdev_open_input_devices(true);
    for (int i = before; i < sdlop_evdev_raw.num_devices; ++i) {
        if (!sdlop_evdev_spawn_device_thread(i)) {
            SDL_SetError("Could not start device input thread");
            return;
        }
    }
    return;
#endif
    atomic_store_explicit(&sdlop_evdev_raw.sensor_rescan_request, true, memory_order_relaxed);
    uint64_t token = SDLOP_CONTROL_RESCAN;
    ssize_t result;
    do {
        result = write(sdlop_evdev_raw.control_fd, &token, sizeof(token));
    } while (result < 0 && errno == EINTR);
    if (result != (ssize_t)sizeof(token)) {
        atomic_store_explicit(&sdlop_evdev_raw.sensor_rescan_request, false, memory_order_relaxed);
        SDL_SetError("sensor re-scan request failed");
        return;
    }
    Uint64 deadline = SDLOP_MonotonicNS() + 200000000ull; /* 200 ms */
    while (atomic_load_explicit(&sdlop_evdev_raw.sensor_rescan_request, memory_order_acquire)) {
        if (SDLOP_MonotonicNS() > deadline) {
            atomic_store_explicit(&sdlop_evdev_raw.sensor_rescan_request, false, memory_order_relaxed);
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
    if (!sdlop_evdev_raw.running) {
        if (!sdlop_evdev_raw_input_init(true)) {
            /* no readable /dev/input (or no keyboard+pointer for winsys
             * policy): sensors are simply absent, not an init failure */
            SDL_ClearError();
        }
    } else if (!sdlop_evdev_raw.sensors_on) {
        SDLOP_RawInputAddSensors();
    }
    sdlop_evdev_raw.sensors_on = true;
    atomic_store_explicit(&sdlop_sensor_callbacks_enabled, true, memory_order_release);
    for (int i = 0; i < sdlop_evdev_raw.num_devices; ++i) {
        SDLOP_RawDevice *dev = &sdlop_evdev_raw.devices[i];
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
    for (int i = 0; i < sdlop_evdev_raw.num_devices; ++i) {
        atomic_store_explicit(&sdlop_evdev_raw.devices[i].sensor_instance_id, 0, memory_order_relaxed);
    }
    /* The next sensor init must re-arm classification (and, if the worker is
     * still running for video, trigger a re-scan). Leaving this set would let
     * a later video-only init silently keep the sensor source alive. */
    sdlop_evdev_raw.sensors_on = false;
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

