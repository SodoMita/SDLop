/*
  SDLop - sensor web backend (DeviceMotionEvent), split from SDL_sensor.c (SDL3 layout).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/


#include "sensor/SDL_sensor_internal.h"

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_sensor.h>



/* ------------------------------------------------------------------ */
/* The web backend: the page's DeviceMotionEvent, shaped like SDL3's    */
/* emscripten backend (src/sensor/emscripten/SDL_emscriptensensor.c):   */
/* two devices always present, "Accelerometer" and "Gyroscope", the     */
/* non-portable type is the sensor type, readings are collected in      */
/* SDLOP_WebOnSensor() and delivered by Update() - which the event      */
/* pump calls through SDL_UpdateSensors(), exactly as SDL3 does.        */
/*                                                                      */
/* A wasm module has no device access of its own, so the numbers come   */
/* from the runtime (web/sdlop.mjs), already converted the way SDL3     */
/* converts them: accelerationIncludingGravity re-normalized so its     */
/* gravity part is SDL_STANDARD_GRAVITY, rotationRate in rad/s with the */
/* DOM's (alpha, beta, gamma) mapped to SDL's (x, y, z).                */
/*                                                                      */
/* Instance ids are tagged (0x5745 = "WE") instead of being handed out  */
/* by a global object-id counter (SDLop has none): the value is opaque, */
/* and the tag keeps a page sensor from ever looking like an evdev slot */
/* index, which is what the Linux backend keys on.                      */
/* ------------------------------------------------------------------ */

#ifdef SDLOP_WEB

#include "video/web/sdlop_web_host.h"

#define SDLOP_WEB_SENSOR_ID(kind) (0x57450000u | (Uint32)(kind))


SDLOP_WebSensor SDLOP_web_sensors[SDLOP_WEB_SENSOR_COUNT] = {
    { SDL_SENSOR_ACCEL, { 0, 0, 0 }, false, 0 },
    { SDL_SENSOR_GYRO, { 0, 0, 0 }, false, 0 },
};

/* One reading from the page (web/sdlop.mjs -> sdlop_web_on_sensor). It arrives
 * on the DOM path - a plain stack, since the runtime counts every handler that
 * way - so it only stores the numbers: Update() publishes them from the event
 * pump, which is where SDL3's emscripten backend hands them over too. The
 * values are already in SDL units and axes (m/s^2 with the gravity part
 * re-normalized to SDL_STANDARD_GRAVITY, rad/s for the gyroscope).
 * Defined here, next to the sdlop_web_host.h include above: the header is
 * what carries the export_name("sdlop_web_on_sensor") attribute, and losing
 * it silently drops the reading on the floor (the JS side calls a wasm
 * export that no longer exists). */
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

static bool SDLOP_web_sensor_present(SDL_SensorType kind)
{
    return sdlop_host_sensor_available(kind) != 0;
}

static SDL_SensorType SDLOP_web_sensor_kind_at(int device_index)
{
    int index = 0;
    for (int i = 0; i < SDLOP_WEB_SENSOR_COUNT; i++) {
        if (!SDLOP_web_sensor_present(SDLOP_web_sensors[i].type)) {
            continue;
        }
        if (index == device_index) {
            return SDLOP_web_sensors[i].type;
        }
        index++;
    }
    return SDL_SENSOR_INVALID;
}

static bool SDL_WEB_SensorInit(void)
{
    /* SDL_INIT_SENSOR succeeds even when the page has no motion API: that is a
     * session with no sensors, not an error (the dummy driver behaves the same
     * way), and GetCount() reports nothing then. A browser that needs a
     * permission prompt still answers yes here; the prompt happens when a watch
     * starts. */
    return true;
}

static int SDL_WEB_SensorGetCount(void)
{
    int count = 0;
    for (int i = 0; i < SDLOP_WEB_SENSOR_COUNT; i++) {
        if (SDLOP_web_sensor_present(SDLOP_web_sensors[i].type)) {
            count++;
        }
    }
    return count;
}

static void SDL_WEB_SensorDetect(void)
{
    /* the set of kinds does not change while the page runs */
}

static const char *SDL_WEB_SensorGetDeviceName(int device_index)
{
    switch (SDLOP_web_sensor_kind_at(device_index)) {
    case SDL_SENSOR_ACCEL:
        return "Accelerometer"; /* the names SDL3's emscripten backend uses */
    case SDL_SENSOR_GYRO:
        return "Gyroscope";
    default:
        return NULL;
    }
}

static SDL_SensorType SDL_WEB_SensorGetDeviceType(int device_index)
{
    return SDLOP_web_sensor_kind_at(device_index);
}

static int SDL_WEB_SensorGetDeviceNonPortableType(int device_index)
{
    /* SDL3's emscripten backend reports the sensor type as the platform type */
    const SDL_SensorType kind = SDLOP_web_sensor_kind_at(device_index);
    return (kind == SDL_SENSOR_INVALID) ? -1 : (int)kind;
}

static SDL_SensorID SDL_WEB_SensorGetDeviceInstanceID(int device_index)
{
    const SDL_SensorType kind = SDLOP_web_sensor_kind_at(device_index);
    return (kind == SDL_SENSOR_INVALID) ? 0 : SDLOP_WEB_SENSOR_ID(kind);
}

static bool SDL_WEB_SensorOpen(SDL_Sensor *sensor, int device_index)
{
    const SDL_SensorType kind = SDLOP_web_sensor_kind_at(device_index);
    if (kind == SDL_SENSOR_INVALID) {
        return SDL_SetError("No such web sensor");
    }
    SDLOP_WebSensor *entry = &SDLOP_web_sensors[kind == SDL_SENSOR_ACCEL ? 0 : 1];
    if (entry->open_count++ == 0) {
        /* A page may refuse the watch (a motion permission that was never
         * granted): opening still succeeds, the sensor just never delivers a
         * reading, and the next open asks again. */
        sdlop_host_sensor_watch(kind, 1);
    }
    sensor->device_index = device_index;
    return true;
}

static void SDL_WEB_SensorUpdate(SDL_Sensor *sensor)
{
    /* SDL3's emscripten backend: the callback stores the reading, Update()
     * publishes it once. This is what SDL_UpdateSensors() - and so the event
     * pump - drives. */
    const SDL_SensorType kind = (SDL_SensorType)sensor->type;
    if (kind != SDL_SENSOR_ACCEL && kind != SDL_SENSOR_GYRO) {
        return;
    }
    SDLOP_WebSensor *entry = &SDLOP_web_sensors[kind == SDL_SENSOR_ACCEL ? 0 : 1];
    if (!entry->new_data) {
        return;
    }
    entry->new_data = false;
    const Uint64 timestamp = SDL_GetTicksNS();
    SDLOP_SendSensorUpdate(SDLOP_MonotonicNS(), sensor, timestamp, entry->data, SDL_arraysize(entry->data));
}

static void SDL_WEB_SensorClose(SDL_Sensor *sensor)
{
    const SDL_SensorType kind = (SDL_SensorType)sensor->type;
    if (kind != SDL_SENSOR_ACCEL && kind != SDL_SENSOR_GYRO) {
        return;
    }
    SDLOP_WebSensor *entry = &SDLOP_web_sensors[kind == SDL_SENSOR_ACCEL ? 0 : 1];
    if (entry->open_count > 0 && --entry->open_count == 0) {
        entry->new_data = false;
        sdlop_host_sensor_watch(kind, 0);
    }
}

static void SDL_WEB_SensorQuit(void)
{
    for (int i = 0; i < SDLOP_WEB_SENSOR_COUNT; i++) {
        if (SDLOP_web_sensors[i].open_count > 0) {
            SDLOP_web_sensors[i].open_count = 0;
            SDLOP_web_sensors[i].new_data = false;
            sdlop_host_sensor_watch(SDLOP_web_sensors[i].type, 0);
        }
    }
}

SDL_SensorDriver SDL_WEB_SensorDriver = {
    SDL_WEB_SensorInit,
    SDL_WEB_SensorGetCount,
    SDL_WEB_SensorDetect,
    SDL_WEB_SensorGetDeviceName,
    SDL_WEB_SensorGetDeviceType,
    SDL_WEB_SensorGetDeviceNonPortableType,
    SDL_WEB_SensorGetDeviceInstanceID,
    SDL_WEB_SensorOpen,
    SDL_WEB_SensorUpdate,
    SDL_WEB_SensorClose,
    SDL_WEB_SensorQuit,
};

#endif /* SDLOP_WEB */

