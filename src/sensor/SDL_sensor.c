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
    worker's already-open sensor devices) + the stock dummy backend
    (everywhere, including Linux when /dev/input is not readable). Stock SDL3
    ships no Linux sensor driver at all, so this is strictly more.
  - SDL_GetSensorDataRate does not exist in SDL 3.4.20; not implemented.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "internal/sdlop_internal.h"

#include <SDL3/SDL_sensor.h>

#define SDLOP_SENSOR_MAGIC 0x20261129

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

typedef struct SDL_SensorDriver
{
    bool (*Init)(void);
    int (*GetCount)(void);
    void (*Detect)(void);
    const char *(*GetDeviceName)(int device_index);
    SDL_SensorType (*GetDeviceType)(int device_index);
    int (*GetDeviceNonPortableType)(int device_index);
    SDL_SensorID (*GetDeviceInstanceID)(int device_index);
    bool (*Open)(struct SDL_Sensor *sensor, int device_index);
    void (*Update)(struct SDL_Sensor *sensor);
    void (*Close)(struct SDL_Sensor *sensor);
    void (*Quit)(void);
} SDL_SensorDriver;

struct SDL_Sensor
{
    SDL_SensorID instance_id;   /* list key, monotonically increasing, > 0 */
    char *name;                 /* sensor name - system dependent */
    SDL_SensorType type;        /* type of the sensor */
    int non_portable_type;      /* platform dependent type of the sensor */
    float data[16];             /* current state (main-thread copy) */
    SDL_SensorDriver *driver;
    int device_index;           /* index into the evdev worker slots, -1 if none */
    SDL_PropertiesID props;
    int ref_count;              /* reference count for multiple opens */
    struct SDL_Sensor *next;    /* pointer to next sensor we have allocated */
};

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
/* State                                                               */
/* ------------------------------------------------------------------ */

static bool SDL_sensor_driver_enabled[4];

static SDL_SensorDriver *SDL_sensor_drivers[] = {
#ifdef __linux__
    &SDL_EVDEV_SensorDriver,
#endif
    &SDL_DUMMY_SensorDriver,
};

static SDL_Sensor *SDL_sensors = NULL;
static bool SDL_sensors_initialized = false;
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
    SDL_Sensor *sensor = SDL_sensors;
    while (sensor) {
        if (sensor->instance_id == instance_id) {
            break;
        }
        sensor = sensor->next;
    }
    return sensor;
}

SDL_Sensor *SDLOP_FindSensorByDeviceIndex(int device_index)
{
    SDL_Sensor *sensor = SDL_sensors;
    while (sensor) {
        if (sensor->device_index == device_index) {
            break;
        }
        sensor = sensor->next;
    }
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
    num_values = SDL_min(num_values, SDL_arraysize(sensor->data));
    SDL_memcpy(data, sensor->data, (size_t)num_values * sizeof(*data));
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

/* Main thread only. The worker never calls this: it writes raw device slots
 * and publishes readings through the lock-free ring; SDL_PumpEvents()
 * drains the ring and calls this to update sensor->data and, if enabled,
 * the SDL event queue. No lock - the main thread is the only writer of
 * sensor->data and the only reader/writer of the SDL_sensors list. */
void SDLOP_SendSensorUpdate(Uint64 timestamp, SDL_Sensor *sensor, Uint64 sensor_timestamp, const float *data, int num_values)
{
    num_values = SDL_min(num_values, SDL_arraysize(sensor->data));
    SDL_memcpy(sensor->data, data, (size_t)num_values * sizeof(*data));

    if (SDL_EventEnabled(SDL_EVENT_SENSOR_UPDATE)) {
        SDL_Event event;
        SDL_zero(event);
        event.type = SDL_EVENT_SENSOR_UPDATE;
        event.common.timestamp = SDLOP_MonoToSDLTicks(timestamp);
        event.sensor.which = sensor->instance_id;
        num_values = SDL_min(num_values, SDL_arraysize(event.sensor.data));
        SDL_memset(event.sensor.data, 0, sizeof(event.sensor.data));
        SDL_memcpy(event.sensor.data, data, (size_t)num_values * sizeof(*data));
        event.sensor.sensor_timestamp = sensor_timestamp;
        SDLOP_PushEventInternal(&event);
    }
}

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
