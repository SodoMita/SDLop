/*
  SDLop test: evdev sensor source (SDL_INIT_SENSOR -> SDL_Sensor API).

  Creates a synthetic accelerometer via /dev/uinput (INPUT_PROP_ACCELEROMETER
  + ABS_X/Y/Z), lets the raw input worker open it as a sensor, and verifies:

  1. SDL_GetSensors lists it; SDL_OpenSensor/SDL_GetSensorName/Type work.
  2. SDLOP_SetSensorCallback fires on the worker thread - the same thread
     that reads the device - without SDL_PumpEvents (lowest-latency path,
     no lock, no ring, no atomics on the hot path).
  3. SDL_EVENT_SENSOR_UPDATE reaches the SDL queue after SDL_PumpEvents
     (marker published through the existing lock-free ring) and
     SDL_GetSensorData returns the injected values.
  4. Late SDL_Init(SDL_INIT_SENSOR) after the worker already runs
     (SDLOP_RawInputAddSensors re-scan, duplicate skip by devnum).

  Skips cleanly when /dev/uinput or /dev/input are not accessible.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <SDL3/SDLop.h>
#include "internal/sdlop_internal.h"
#include <linux/input-event-codes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "uinput_synth.h"

static atomic_int cb_count;
static atomic_uint_least64_t cb_last_ts;
static atomic_int cb_thread_seen;

static void on_sensor(SDL_SensorID instance_id, SDL_SensorType type, const float *data, int num_values, Uint64 sensor_timestamp_ns, void *userdata)
{
    (void)instance_id; (void)type; (void)data; (void)num_values; (void)userdata;
    atomic_fetch_add(&cb_count, 1);
    atomic_store(&cb_last_ts, sensor_timestamp_ns);
    /* the worker thread is not the main thread - prove the callback runs
       where the device is read, not on the SDL event thread */
    if (!SDLOP_IsMainThread()) {
        atomic_store(&cb_thread_seen, 1);
    }
}

#define CHECK(cond, ...)                          \
    do {                                          \
        if (!(cond)) {                            \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);         \
            fprintf(stderr, "\n");                \
            failures++;                           \
        }                                         \
    } while (0)

int main(void)
{
    int failures = 0;

    setenv("SDL_VIDEODRIVER", "dummy", 1);

    UInputDevice *sensor_dev = uinput_synth_create_sensor("sdlop-test-accel", false);
    if (!sensor_dev) {
        printf("test_sensor_evdev: SKIP (/dev/uinput not accessible)\n");
        return 0;
    }

    if (!SDL_Init(SDL_INIT_SENSOR)) {
        fprintf(stderr, "SDL_Init(SDL_INIT_SENSOR) failed: %s\n", SDL_GetError());
        uinput_synth_destroy(sensor_dev);
        return 1;
    }

    int count = 0;
    SDL_SensorID *sensors = SDL_GetSensors(&count);
    CHECK(sensors != NULL, "SDL_GetSensors returned NULL");
    CHECK(count == 1, "expected 1 sensor, got %d", count);
    SDL_SensorID accel_id = 0;
    if (sensors && count > 0) {
        accel_id = sensors[0];
    }
    SDL_free(sensors);
    if (count < 1) {
        SDL_Quit();
        uinput_synth_destroy(sensor_dev);
        return failures ? 1 : 0;
    }

    SDL_Sensor *accel = SDL_OpenSensor(accel_id);
    CHECK(accel != NULL, "SDL_OpenSensor failed: %s", SDL_GetError());
    CHECK(SDL_GetSensorType(accel) == SDL_SENSOR_ACCEL, "sensor type is ACCEL");
    CHECK(SDL_GetSensorID(accel) == accel_id, "sensor id matches");
    const char *name = SDL_GetSensorName(accel);
    CHECK(name != NULL && SDL_strstr(name, "sdlop-test-accel") != NULL, "sensor name ok");

    /* 2. worker-thread callback: no PumpEvents, no atomics on the hot path */
    CHECK(SDLop_SetSensorCallback(0, on_sensor, NULL), "register sensor callback");
    atomic_store(&cb_count, 0);
    atomic_store(&cb_thread_seen, 0);

    /* inject one accelerometer report: ABS_X/Y/Z + SYN_REPORT */
    uinput_synth_abs(sensor_dev, ABS_X, 123);
    uinput_synth_abs(sensor_dev, ABS_Y, -456);
    uinput_synth_abs(sensor_dev, ABS_Z, 789);
    uinput_synth_syn(sensor_dev);
    SDL_Delay(40); /* worker epoll cycle */

    CHECK(atomic_load(&cb_count) > 0, "sensor callback fired on the worker thread");
    CHECK(atomic_load(&cb_thread_seen) != 0, "callback ran off the main thread (read thread)");
    CHECK(atomic_load(&cb_last_ts) != 0, "callback carried a kernel timestamp");

    /* 3. SDL event path: marker through the lock-free ring -> PumpEvents */
    SDL_SetEventEnabled(SDL_EVENT_SENSOR_UPDATE, true);
    uinput_synth_abs(sensor_dev, ABS_X, 11);
    uinput_synth_abs(sensor_dev, ABS_Y, 22);
    uinput_synth_abs(sensor_dev, ABS_Z, 33);
    uinput_synth_syn(sensor_dev);
    SDL_Delay(40);
    SDL_PumpEvents();

    SDL_Event event;
    bool got_sensor_event = false;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_SENSOR_UPDATE) {
            got_sensor_event = true;
            CHECK(event.sensor.which == accel_id, "sensor event which matches");
            CHECK(event.sensor.data[0] == 11.0f, "event data[0] = %f", event.sensor.data[0]);
            CHECK(event.sensor.data[1] == 22.0f, "event data[1] = %f", event.sensor.data[1]);
            CHECK(event.sensor.data[2] == 33.0f, "event data[2] = %f", event.sensor.data[2]);
        }
    }
    CHECK(got_sensor_event, "SDL_EVENT_SENSOR_UPDATE reached the queue");

    float data[16];
    CHECK(SDL_GetSensorData(accel, data, 16), "SDL_GetSensorData ok");
    CHECK(data[0] == 11.0f, "GetSensorData[0] = %f", data[0]);
    CHECK(data[1] == 22.0f, "GetSensorData[1] = %f", data[1]);
    CHECK(data[2] == 33.0f, "GetSensorData[2] = %f", data[2]);

    /* 4. late init: quit sensors, re-init -> worker already running, re-scan */
    SDL_QuitSubSystem(SDL_INIT_SENSOR);
    SDL_Delay(20);
    CHECK(SDL_Init(SDL_INIT_SENSOR), "late SDL_Init(SDL_INIT_SENSOR) ok");
    SDL_SensorID *sensors2 = SDL_GetSensors(&count);
    CHECK(sensors2 != NULL && count == 1, "late re-scan lists the sensor again (%d)", count);
    SDL_free(sensors2);

    SDLop_UnsetSensorCallback(on_sensor);
    SDL_CloseSensor(accel);
    SDL_Quit();
    uinput_synth_destroy(sensor_dev);
    printf("test_sensor_evdev: %s\n", failures ? "FAIL" : "ok");
    return failures ? 1 : 0;
}
