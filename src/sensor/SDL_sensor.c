/*
  SDLop - sensor subsystem core.

  Adapted from SDL 3.4.20 src/sensor/SDL_sensor.c (C) Sam Lantinga, zlib
  license. Differences from upstream, on purpose:

  - No mutex. SDLop delivers events on the main thread (see SDL_pen.c:
    "Single-threaded ... so no lock"); the evdev worker never touches the
    SDL_Sensor list or sensor->data - it writes raw device slots
    (sdlop_evdev.c owns those) and publishes readings through the existing
    lock-free SPSC ring that SDL_PumpEvents() already drains. The main thread
    is the only reader of the list and the only writer of sensor->data, so
    there is nothing to lock. The upstream SDL_LockSensors/SDL_GUARDED_BY
    machinery is gone.
  - The driver table is evdev (Linux, a thin read-only view of the raw input
    worker's already-open sensor devices) + the web backend (the page's
    DeviceMotionEvent, via the sdlop_web host ABI) + the stock dummy backend
    (everywhere, including Linux when /dev/input is not readable, and the web
    when the browser has no motion API). Stock SDL3 ships no Linux sensor
    driver at all, so this is strictly more.
  - SDL_GetSensorDataRate does not exist in SDL 3.4.20; not implemented.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sensor/SDL_sensor_internal.h"

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_sensor.h>


/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* The dummy backend (stock SDL3 logic, verbatim)                      */
/* ------------------------------------------------------------------ */

static bool SDL_DUMMY_SensorInit(void) { return true; }
static int SDL_DUMMY_SensorGetCount(void) { return 0; }
static void SDL_DUMMY_SensorDetect(void) {}
static const char *SDL_DUMMY_SensorGetDeviceName(int device_index) { (void)device_index; return NULL; }
static SDL_SensorType SDL_DUMMY_SensorGetDeviceType(int device_index) { (void)device_index; return SDL_SENSOR_INVALID; }
static int SDL_DUMMY_SensorGetDeviceNonPortableType(int device_index) { (void)device_index; return -1; }
static SDL_SensorID SDL_DUMMY_SensorGetDeviceInstanceID(int device_index) { (void)device_index; return 0; }
static bool SDL_DUMMY_SensorOpen(struct SDL_Sensor *sensor, int device_index)
{
    (void)sensor; (void)device_index;
    return SDL_Unsupported();
}
static void SDL_DUMMY_SensorUpdate(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_DUMMY_SensorClose(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_DUMMY_SensorQuit(void) {}

static SDL_SensorDriver SDL_DUMMY_SensorDriver = {
    SDL_DUMMY_SensorInit,
    SDL_DUMMY_SensorGetCount,
    SDL_DUMMY_SensorDetect,
    SDL_DUMMY_SensorGetDeviceName,
    SDL_DUMMY_SensorGetDeviceType,
    SDL_DUMMY_SensorGetDeviceNonPortableType,
    SDL_DUMMY_SensorGetDeviceInstanceID,
    SDL_DUMMY_SensorOpen,
    SDL_DUMMY_SensorUpdate,
    SDL_DUMMY_SensorClose,
    SDL_DUMMY_SensorQuit,
};

/* ------------------------------------------------------------------ */
/* The evdev backend: a read-only view of the raw input worker's       */
/* already-open sensor devices (sdlop_evdev.c owns classification,     */
/* opening and reading). Main thread only.                             */
/* ------------------------------------------------------------------ */

#ifdef __linux__

static bool SDL_EVDEV_SensorInit(void) { return true; }
static int SDL_EVDEV_SensorGetCount(void) { return SDLOP_EvdevSensorCount(); }
static void SDL_EVDEV_SensorDetect(void) {}
static const char *SDL_EVDEV_SensorGetDeviceName(int device_index) { return SDLOP_EvdevSensorName(device_index); }
static SDL_SensorType SDL_EVDEV_SensorGetDeviceType(int device_index) { return SDLOP_EvdevSensorType(device_index); }
static int SDL_EVDEV_SensorGetDeviceNonPortableType(int device_index) { return SDLOP_EvdevSensorNonPortableType(device_index); }
static SDL_SensorID SDL_EVDEV_SensorGetDeviceInstanceID(int device_index) { return SDLOP_EvdevSensorInstanceID(device_index); }

static bool SDL_EVDEV_SensorOpen(struct SDL_Sensor *sensor, int device_index)
{
    /* The device is already open in the worker. The driver index is an
     * ordinal among sensors; SDL_Sensors are keyed by the raw device slot,
     * so map it back or GetSensorData/events will look up the wrong sensor. */
    if (sensor) {
        sensor->device_index = SDLOP_EvdevSensorDeviceIndex(device_index);
    }
    return true;
}

static void SDL_EVDEV_SensorUpdate(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_EVDEV_SensorClose(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_EVDEV_SensorQuit(void) {}

static SDL_SensorDriver SDL_EVDEV_SensorDriver = {
    SDL_EVDEV_SensorInit,
    SDL_EVDEV_SensorGetCount,
    SDL_EVDEV_SensorDetect,
    SDL_EVDEV_SensorGetDeviceName,
    SDL_EVDEV_SensorGetDeviceType,
    SDL_EVDEV_SensorGetDeviceNonPortableType,
    SDL_EVDEV_SensorGetDeviceInstanceID,
    SDL_EVDEV_SensorOpen,
    SDL_EVDEV_SensorUpdate,
    SDL_EVDEV_SensorClose,
    SDL_EVDEV_SensorQuit,
};

#endif /* __linux__ */

/* ------------------------------------------------------------------ */
/* The Android backend: a thin read-only view of the one accelerometer    */
/* android_PumpEvents() keeps latched in sdlop_android.accel[] (that file  */
/* owns receiving SensorEvent samples bridged over JNI from Java's        */
/* SensorEventListener - see sdlop_android_jni.c:nativeAccel() and         */
/* SDLOPActivity.java). This JNI bridge is the only path on a stock,       */
/* unrooted device: phone accelerometers normally aren't exposed to apps   */
/* as /dev/input (evdev) nodes the way touchscreens/keyboards/gamepads     */
/* are, only through android.hardware.SensorManager. On a rooted device    */
/* where /dev/input is actually readable, though, the real evdev node       */
/* (when present) IS preferred over this bridge - see                      */
/* SDL_ANDROID_SensorGetCount()'s SDLOP_EvdevHasAccelerometer() check and   */
/* raw_input_wanted()'s sensors_on carve-out in sdlop_evdev.c - since real  */
/* evdev data skips the JNI hop and avoids reporting the same physical      */
/* sensor twice. GetCount()/Open() otherwise only report real presence     */
/* (SDLOP_AndroidState.has_accel, set once from Java before this subsystem */
/* can even be queried - see nativeInit()), so an Android device/emulator  */
/* with no accelerometer at all still correctly reports zero sensors       */
/* instead of a fake always-present one.                                   */
/* ------------------------------------------------------------------ */

#ifdef __ANDROID__

#include "../video/android/sdlop_android_internal.h"

#define SDLOP_ANDROID_ACCEL_INSTANCE_ID 900001u

static bool SDL_ANDROID_SensorInit(void) { return true; }
static int SDL_ANDROID_SensorGetCount(void)
{
    /* Prefer a real evdev accelerometer when the device is rooted enough to
     * make /dev/input readable (SDLOP_EvdevSensorsInit always attempts this,
     * including on Android - see raw_input_wanted()'s sensors_on carve-out
     * in sdlop_evdev.c - and silently finds nothing without root, the same
     * as every other Linux evdev consumer). Real evdev data skips the
     * SensorManager JNI hop entirely, and suppressing this driver's count
     * avoids reporting the same physical accelerometer twice when both
     * paths can see it. Re-checked on every call, so this tracks evdev
     * live, not just at startup. */
    if (SDLOP_EvdevHasAccelerometer()) {
        return 0;
    }
    return sdlop_android.has_accel ? 1 : 0;
}
static void SDL_ANDROID_SensorDetect(void) {}
static const char *SDL_ANDROID_SensorGetDeviceName(int device_index) { (void)device_index; return "Android Accelerometer"; }
static SDL_SensorType SDL_ANDROID_SensorGetDeviceType(int device_index) { (void)device_index; return SDL_SENSOR_ACCEL; }
static int SDL_ANDROID_SensorGetDeviceNonPortableType(int device_index) { (void)device_index; return -1; }
static SDL_SensorID SDL_ANDROID_SensorGetDeviceInstanceID(int device_index) { (void)device_index; return SDLOP_ANDROID_ACCEL_INSTANCE_ID; }

static bool SDL_ANDROID_SensorOpen(struct SDL_Sensor *sensor, int device_index)
{
    (void)device_index;
    if (sensor) {
        /* Matched by android_PumpEvents()'s SDLOP_FindSensorByDeviceIndex()
         * call when a fresh SDLOP_ANDROID_EVENT_ACCEL sample is drained. */
        sensor->device_index = SDLOP_ANDROID_ACCEL_DEVICE_INDEX;
        /* Seed with whatever the last-known reading is (zero before the
         * first SensorEvent has arrived) so a caller that reads data right
         * after SDL_OpenSensor doesn't see uninitialized memory. */
        sensor->data[0] = sdlop_android.accel[0];
        sensor->data[1] = sdlop_android.accel[1];
        sensor->data[2] = sdlop_android.accel[2];
    }
    return true;
}

static void SDL_ANDROID_SensorUpdate(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_ANDROID_SensorClose(struct SDL_Sensor *sensor) { (void)sensor; }
static void SDL_ANDROID_SensorQuit(void) {}

static SDL_SensorDriver SDL_ANDROID_SensorDriver = {
    SDL_ANDROID_SensorInit,
    SDL_ANDROID_SensorGetCount,
    SDL_ANDROID_SensorDetect,
    SDL_ANDROID_SensorGetDeviceName,
    SDL_ANDROID_SensorGetDeviceType,
    SDL_ANDROID_SensorGetDeviceNonPortableType,
    SDL_ANDROID_SensorGetDeviceInstanceID,
    SDL_ANDROID_SensorOpen,
    SDL_ANDROID_SensorUpdate,
    SDL_ANDROID_SensorClose,
    SDL_ANDROID_SensorQuit,
};

#endif /* __ANDROID__ */

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

static bool SDL_sensor_driver_enabled[4];

#ifdef _WIN32
extern SDL_SensorDriver SDL_WINDOWS_SensorDriver;
#endif
#ifdef SDLOP_WEB
extern SDL_SensorDriver SDL_WEB_SensorDriver;
#endif
static SDL_SensorDriver *SDL_sensor_drivers[] = {
#ifdef __linux__
    &SDL_EVDEV_SensorDriver,
#endif
#ifdef __ANDROID__
    &SDL_ANDROID_SensorDriver,
#endif
#ifdef _WIN32
    &SDL_WINDOWS_SensorDriver,
#endif
#ifdef SDLOP_WEB
    &SDL_WEB_SensorDriver,
#endif
    &SDL_DUMMY_SensorDriver,
};

static SDL_Sensor *SDL_sensors = NULL;
static bool SDL_sensors_initialized = false;
static SDL_Mutex *SDL_sensor_lock = NULL;
#ifdef __linux__
static SDL_SensorID SDL_next_sensor_instance_id = 1;
#endif

/* Mirrors SDL_SetEventEnabled(SDL_EVENT_SENSOR_UPDATE) for the evdev
   worker (main thread writes via SDLOP_SetSensorEventsEnabled, the worker
   reads relaxed - a stale value only drops or spills one ring marker,
   never a callback). Defined here (core) so the flag exists on every
   platform; the worker only exists on Linux. SDL_EVENT_SENSOR_UPDATE is
   enabled by default, so the worker must arm its marker path at sensor
   init even if the application never calls SDL_SetEventEnabled(). */
static _Atomic bool sdlop_sensor_events_enabled = true;

void SDLOP_LockSensors(void)
{
    if (SDL_sensor_lock) {
        SDL_LockMutex(SDL_sensor_lock);
    }
}

void SDLOP_UnlockSensors(void)
{
    if (SDL_sensor_lock) {
        SDL_UnlockMutex(SDL_sensor_lock);
    }
}

void SDLOP_SetSensorEventsEnabled(bool enabled)
{
    atomic_store_explicit(&sdlop_sensor_events_enabled, enabled, memory_order_relaxed);
}

bool SDLOP_SensorEventsEnabled(void)
{
    return atomic_load_explicit(&sdlop_sensor_events_enabled, memory_order_relaxed);
}

#define CHECK_SENSOR_MAGIC(sensor, result)                          \
    CHECK_PARAM(!SDLOP_SensorValid(sensor)) {                       \
        SDL_InvalidParamError("sensor");                            \
        return result;                                              \
    }

/* ------------------------------------------------------------------ */
/* Internal helpers (main thread owns the list)                        */
/* ------------------------------------------------------------------ */

#ifdef __linux__

SDL_SensorID SDLOP_AddSensor(const char *name, SDL_SensorType type, int non_portable_type, int device_index)
{
    SDL_Sensor *sensor = (SDL_Sensor *)SDL_calloc(1, sizeof(*sensor));
    if (!sensor) {
        return 0;
    }
    sensor->instance_id = SDL_next_sensor_instance_id++;
    if (sensor->instance_id == 0) {
        sensor->instance_id = SDL_next_sensor_instance_id++;
    }
    sensor->name = SDL_strdup(name ? name : "Unnamed sensor");
    if (!sensor->name) {
        SDL_free(sensor);
        return 0;
    }
    sensor->type = type;
    sensor->non_portable_type = non_portable_type;
    sensor->device_index = device_index;
    sensor->driver = &SDL_EVDEV_SensorDriver;
    sensor->ref_count = 1;
    sensor->next = SDL_sensors;
    SDL_sensors = sensor;
    return sensor->instance_id;
}

void SDLOP_RemoveSensor(SDL_SensorID instance_id)
{
    SDL_Sensor *sensor = SDL_sensors;
    SDL_Sensor *prev = NULL;
    while (sensor) {
        if (sensor->instance_id == instance_id) {
            if (prev) {
                prev->next = sensor->next;
            } else {
                SDL_sensors = sensor->next;
            }
            SDL_free(sensor->name);
            SDL_DestroyProperties(sensor->props);
            SDL_free(sensor);
            return;
        }
        prev = sensor;
        sensor = sensor->next;
    }
}

void SDLOP_RemoveAllSensors(void)
{
    while (SDL_sensors) {
        SDL_Sensor *next = SDL_sensors->next;
        SDL_free(SDL_sensors->name);
        SDL_DestroyProperties(SDL_sensors->props);
        SDL_free(SDL_sensors);
        SDL_sensors = next;
    }
}

#endif /* __linux__ */

SDL_Sensor *SDLOP_FindSensorByID(SDL_SensorID instance_id)
{
    SDL_Sensor *sensor;
    SDLOP_LockSensors();
    sensor = SDL_sensors;
    while (sensor) {
        if (sensor->instance_id == instance_id) {
            break;
        }
        sensor = sensor->next;
    }
    SDLOP_UnlockSensors();
    return sensor;
}

SDL_Sensor *SDLOP_FindSensorByDeviceIndex(int device_index)
{
    SDL_Sensor *sensor;
    SDLOP_LockSensors();
    sensor = SDL_sensors;
    while (sensor) {
        if (sensor->device_index == device_index) {
            break;
        }
        sensor = sensor->next;
    }
    SDLOP_UnlockSensors();
    return sensor;
}

bool SDLOP_SensorValid(SDL_Sensor *sensor)
{
    return sensor && sensor->instance_id != 0;
}

/* Main thread. Never fails for lack of /dev/input: that just means no
   sensors, like SDL3's dummy backend on Linux. */
bool SDLOP_InitSensors(void)
{
    if (SDL_sensors_initialized) {
        return true;
    }
    if (!SDL_sensor_lock) {
        SDL_sensor_lock = SDL_CreateMutex();
        if (!SDL_sensor_lock) {
            return false;
        }
    }
    /* Sync the worker's marker flag with the public event mask: sensor
       events are enabled by default, and an app may also have disabled
       them before this (late) subsystem init. */
    SDLOP_SetSensorEventsEnabled(SDL_EventEnabled(SDL_EVENT_SENSOR_UPDATE));
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        if (SDL_sensor_drivers[i] && SDL_sensor_drivers[i]->Init()) {
            SDL_sensor_driver_enabled[i] = true;
        }
    }
    SDL_sensors_initialized = true;
#ifdef __linux__
    SDLOP_EvdevSensorsInit();
#endif
    return true;
}

void SDLOP_QuitSensors(void)
{
#ifdef __linux__
    SDLOP_EvdevSensorsQuit();
#endif
    if (!SDL_sensors_initialized) {
        return;
    }
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        if (SDL_sensor_drivers[i] && SDL_sensor_driver_enabled[i]) {
            SDL_sensor_drivers[i]->Quit();
            SDL_sensor_driver_enabled[i] = false;
        }
    }
    /* The list is rebuilt from the worker's slots on the next init. Without
     * this, stale sensors survive SDL_Quit/SDL_Init cycles and leak. */
    SDLOP_RemoveAllSensors();
    SDL_sensors_initialized = false;
    if (SDL_sensor_lock) {
        SDL_DestroyMutex(SDL_sensor_lock);
        SDL_sensor_lock = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/* SDL 3.4.20's SDL_SensorsInitialized()/SDL_QuitSensors() are internal
 * globals, not part of the public headers: exporting them would make the
 * api_exports_check gate fail. SDLop's subsystem teardown is handled by
 * SDLOP_QuitSensors() above, so they are intentionally absent here. */

SDL_SensorID *SDL_GetSensors(int *count)
{
    int total_sensors = 0;
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        total_sensors += SDL_sensor_drivers[i]->GetCount();
    }

    SDL_SensorID *sensors = (SDL_SensorID *)SDL_malloc((size_t)(total_sensors + 1) * sizeof(*sensors));
    if (!sensors) {
        if (count) {
            *count = 0;
        }
        return NULL;
    }
    if (count) {
        *count = total_sensors;
    }

    int sensor_index = 0;
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        int num_sensors = SDL_sensor_drivers[i]->GetCount();
        for (int device_index = 0; device_index < num_sensors; ++device_index) {
            SDL_assert(sensor_index < total_sensors);
            sensors[sensor_index] = SDL_sensor_drivers[i]->GetDeviceInstanceID(device_index);
            SDL_assert(sensors[sensor_index] > 0);
            ++sensor_index;
        }
    }
    SDL_assert(sensor_index == total_sensors);
    sensors[sensor_index] = 0;
    return sensors;
}

static bool SDL_GetDriverAndSensorIndex(SDL_SensorID instance_id, SDL_SensorDriver **driver, int *driver_index)
{
    if (instance_id > 0) {
        for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
            int num_sensors = SDL_sensor_drivers[i]->GetCount();
            for (int device_index = 0; device_index < num_sensors; ++device_index) {
                if (SDL_sensor_drivers[i]->GetDeviceInstanceID(device_index) == instance_id) {
                    *driver = SDL_sensor_drivers[i];
                    *driver_index = device_index;
                    return true;
                }
            }
        }
    }
    SDL_SetError("Sensor %" SDL_PRIu32 " not found", instance_id);
    return false;
}

const char *SDL_GetSensorNameForID(SDL_SensorID instance_id)
{
    SDL_SensorDriver *driver;
    int device_index;
    const char *name = NULL;
    if (SDL_GetDriverAndSensorIndex(instance_id, &driver, &device_index)) {
        name = SDLOP_GetPersistentString(driver->GetDeviceName(device_index));
    }
    return name;
}

SDL_SensorType SDL_GetSensorTypeForID(SDL_SensorID instance_id)
{
    SDL_SensorDriver *driver;
    int device_index;
    SDL_SensorType type = SDL_SENSOR_INVALID;
    if (SDL_GetDriverAndSensorIndex(instance_id, &driver, &device_index)) {
        type = driver->GetDeviceType(device_index);
    }
    return type;
}

int SDL_GetSensorNonPortableTypeForID(SDL_SensorID instance_id)
{
    SDL_SensorDriver *driver;
    int device_index;
    int type = -1;
    if (SDL_GetDriverAndSensorIndex(instance_id, &driver, &device_index)) {
        type = driver->GetDeviceNonPortableType(device_index);
    }
    return type;
}

SDL_PropertiesID SDL_GetSensorProperties(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return 0;
    }
    if (sensor->props == 0) {
        sensor->props = SDL_CreateProperties();
    }
    return sensor->props;
}

SDL_Sensor *SDL_GetSensorFromID(SDL_SensorID instance_id)
{
    return SDLOP_FindSensorByID(instance_id);
}

SDL_Sensor *SDL_OpenSensor(SDL_SensorID instance_id)
{
    SDL_SensorDriver *driver;
    int device_index;

    if (!SDL_GetDriverAndSensorIndex(instance_id, &driver, &device_index)) {
        return NULL;
    }

    SDL_Sensor *sensorlist = SDL_sensors;
    while (sensorlist) {
        if (instance_id == sensorlist->instance_id) {
            ++sensorlist->ref_count;
            return sensorlist;
        }
        sensorlist = sensorlist->next;
    }

    SDL_Sensor *sensor = (SDL_Sensor *)SDL_calloc(1, sizeof(*sensor));
    if (!sensor) {
        return NULL;
    }
    sensor->instance_id = instance_id;
    sensor->driver = driver;
    sensor->type = driver->GetDeviceType(device_index);
    sensor->non_portable_type = driver->GetDeviceNonPortableType(device_index);
    sensor->device_index = -1;

    const char *sensorname = driver->GetDeviceName(device_index);
    if (sensorname) {
        sensor->name = SDL_strdup(sensorname);
        if (!sensor->name) {
            SDL_free(sensor);
            return NULL;
        }
    }

    if (!driver->Open(sensor, device_index)) {
        SDL_free(sensor->name);
        SDL_free(sensor);
        return NULL;
    }

    ++sensor->ref_count;
    sensor->next = SDL_sensors;
    SDL_sensors = sensor;

    driver->Update(sensor);
    return sensor;
}

const char *SDL_GetSensorName(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return NULL;
    }
    return SDLOP_GetPersistentString(sensor->name);
}

SDL_SensorType SDL_GetSensorType(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return SDL_SENSOR_INVALID;
    }
    return sensor->type;
}

int SDL_GetSensorNonPortableType(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return -1;
    }
    return sensor->non_portable_type;
}

SDL_SensorID SDL_GetSensorID(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return 0;
    }
    return sensor->instance_id;
}

bool SDL_GetSensorData(SDL_Sensor *sensor, float *data, int num_values)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return false;
    }
    if (!data) {
        SDL_InvalidParamError("data");
        return false;
    }
    SDLOP_LockSensors();
    num_values = SDL_min(num_values, (int)SDL_arraysize(sensor->data));
    SDL_memcpy(data, sensor->data, (size_t)num_values * sizeof(*data));
    SDLOP_UnlockSensors();
    return true;
}

void SDL_CloseSensor(SDL_Sensor *sensor)
{
    SDL_Sensor *sensorlist;
    SDL_Sensor *sensorlistprev;

    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return;
    }

    if (--sensor->ref_count > 0) {
        return;
    }

    SDL_DestroyProperties(sensor->props);
    sensor->driver->Close(sensor);
    sensor->device_index = -1;

    sensorlist = SDL_sensors;
    sensorlistprev = NULL;
    while (sensorlist) {
        if (sensor == sensorlist) {
            if (sensorlistprev) {
                sensorlistprev->next = sensorlist->next;
            } else {
                SDL_sensors = sensorlist->next;
            }
            break;
        }
        sensorlistprev = sensorlist;
        sensorlist = sensorlist->next;
    }

    SDL_free(sensor->name);
    SDL_free(sensor);
}

/* Not a public SDL 3.4.20 API; keep it internal so no undeclared symbol is
 * exported by the shared library (see tools/api_exports_check.sh). */
static void update_sensor(SDL_Sensor *sensor)
{
    if (!SDLOP_SensorValid(sensor)) {
        SDL_InvalidParamError("sensor");
        return;
    }
    sensor->driver->Update(sensor);
}

void SDL_UpdateSensors(void)
{
    if (!SDL_WasInit(SDL_INIT_SENSOR)) {
        return;
    }
    for (SDL_Sensor *sensor = SDL_sensors; sensor; sensor = sensor->next) {
        update_sensor(sensor);
    }
    for (int i = 0; i < (int)SDL_arraysize(SDL_sensor_drivers); ++i) {
        SDL_sensor_drivers[i]->Detect();
    }
}

/* Called by platform backends (evdev worker, Windows COM callbacks) and the
 * main thread. sensor->data and instance_id are protected by the sensor lock. */
void SDLOP_SendSensorUpdate(Uint64 timestamp, SDL_Sensor *sensor, Uint64 sensor_timestamp, const float *data, int num_values)
{
    SDL_Event event;
    bool send_event = SDL_EventEnabled(SDL_EVENT_SENSOR_UPDATE);
    int sensor_n = SDL_min(num_values, (int)SDL_arraysize(sensor->data));

    SDLOP_LockSensors();
    SDL_memcpy(sensor->data, data, (size_t)sensor_n * sizeof(*data));
    if (send_event) {
        SDL_zero(event);
        event.type = SDL_EVENT_SENSOR_UPDATE;
        event.common.timestamp = SDLOP_MonoToSDLTicks(timestamp);
        event.sensor.which = sensor->instance_id;
        sensor_n = SDL_min(num_values, (int)SDL_arraysize(event.sensor.data));
        SDL_memcpy(event.sensor.data, data, (size_t)sensor_n * sizeof(*data));
        event.sensor.sensor_timestamp = sensor_timestamp;
    }
    SDLOP_UnlockSensors();

    if (send_event) {
        SDLOP_PushEventInternal(&event);
    }
}

#ifdef SDLOP_WEB
/* One reading from the page (web/sdlop.mjs -> sdlop_web_on_sensor). It arrives
 * on the DOM path - a plain stack, since the runtime counts every handler that
 * way - so it only stores the numbers: Update() publishes them from the event
 * pump, which is where SDL3's emscripten backend hands them over too. The
 * values are already in SDL units and axes (m/s^2 with the gravity part
 * re-normalized to SDL_STANDARD_GRAVITY, rad/s for the gyroscope). */
void SDLOP_WebOnSensor(int kind, double x, double y, double z)
{
    if (kind != SDL_SENSOR_ACCEL && kind != SDL_SENSOR_GYRO) {
        return; /* not a kind this backend reports */
    }
    SDLOP_WebSensor *entry = &SDLOP_web_sensors[kind == SDL_SENSOR_ACCEL ? 0 : 1];
    entry->data[0] = (float)x;
    entry->data[1] = (float)y;
    entry->data[2] = (float)z;
    entry->new_data = true;
}
#endif /* SDLOP_WEB */

#ifndef __linux__
bool SDLop_SetSensorCallback(SDL_SensorID instance_id, SDLop_SensorCallback cb, void *userdata)
{
    (void)instance_id;
    (void)userdata;
    if (!cb) {
        return SDL_SetError("NULL callback");
    }
    return SDL_SetError("Sensor callbacks are not supported on this platform");
}

void SDLop_UnsetSensorCallback(SDLop_SensorCallback cb)
{
    (void)cb;
}

void SDLOP_SensorCallbacksQuit(void)
{
}
#endif
