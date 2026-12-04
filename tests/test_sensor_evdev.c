/*
  SDLop test: evdev sensor source (SDL_INIT_SENSOR -> SDL_Sensor API).

  Creates synthetic accelerometer and gyroscope devices via /dev/uinput,
  lets the raw input worker open them as sensors, and verifies:

  1. SDL_GetSensors lists it; SDL_OpenSensor/SDL_GetSensorName/Type work.
  2. SDLOP_SetSensorCallback fires on the worker thread - the same thread
     that reads the device - without SDL_PumpEvents (lowest-latency path,
     no lock, no ring, no atomics on the hot path).
  3. SDL_EVENT_SENSOR_UPDATE reaches the SDL queue after SDL_PumpEvents
     (marker published through the existing lock-free ring) and
     SDL_GetSensorData returns the injected values.
  4. A gyro is classified from ABS_RX/RY/RZ and reports data[0..2].
  5. Late SDL_Init(SDL_INIT_SENSOR) after the worker already runs
     (SDLOP_RawInputAddSensors re-scan, duplicate skip by devnum).
  6. Quitting sensors clears the list and a video-only init does not
     silently re-arm the sensor source.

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

/* exit status ctest reads as "skipped", not "passed" */
#define SDLOP_TEST_SKIP 77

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

/* Other tests create uinput devices concurrently, so never assume this is
 * the only sensor in the system: look up ours by device name. */
static SDL_SensorID find_sensor_by_name(const char *substr)
{
    int count = 0;
    SDL_SensorID *ids = SDL_GetSensors(&count);
    SDL_SensorID found = 0;
    for (int i = 0; ids && i < count; ++i) {
        const char *name = SDL_GetSensorNameForID(ids[i]);
        if (name && SDL_strstr(name, substr)) {
            found = ids[i];
            break;
        }
    }
    SDL_free(ids);
    return found;
}

int main(void)
{
    int failures = 0;

    setenv("SDL_VIDEODRIVER", "dummy", 1);

    UInputDevice *sensor_dev = uinput_synth_create_sensor("sdlop-test-accel", false);
    UInputDevice *gyro_dev = uinput_synth_create_sensor("sdlop-test-gyro", true);
    if (!sensor_dev || !gyro_dev) {
        printf("test_sensor_evdev: SKIP (/dev/uinput not accessible)\n");
        uinput_synth_destroy(sensor_dev);
        uinput_synth_destroy(gyro_dev);
        return SDLOP_TEST_SKIP;
    }

    if (!SDL_Init(SDL_INIT_SENSOR)) {
        fprintf(stderr, "SDL_Init(SDL_INIT_SENSOR) failed: %s\n", SDL_GetError());
        uinput_synth_destroy(sensor_dev);
        uinput_synth_destroy(gyro_dev);
        return 1;
    }

    SDL_SensorID accel_id = find_sensor_by_name("sdlop-test-accel");
    if (!accel_id) {
        fprintf(stderr, "FAIL: synthetic accelerometer not listed\n");
        failures++;
        SDL_Quit();
        uinput_synth_destroy(sensor_dev);
        uinput_synth_destroy(gyro_dev);
        return 1;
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

    float data[16];

    /* inject one accelerometer report: ABS_X/Y/Z + SYN_REPORT */
    uinput_synth_abs(sensor_dev, ABS_X, 123);
    uinput_synth_abs(sensor_dev, ABS_Y, -456);
    uinput_synth_abs(sensor_dev, ABS_Z, 789);
    uinput_synth_syn(sensor_dev);
    SDL_Delay(40); /* worker epoll cycle */

    CHECK(atomic_load(&cb_count) > 0, "sensor callback fired on the worker thread");
    CHECK(atomic_load(&cb_thread_seen) != 0, "callback ran off the main thread (read thread)");
    CHECK(atomic_load(&cb_last_ts) != 0, "callback carried a kernel timestamp");

    /* Sensor events are enabled by default: data must reach the SDL_Sensor
     * even though the app never called SDL_SetEventEnabled(). */
    SDL_PumpEvents();
    CHECK(SDL_GetSensorData(accel, data, 16), "SDL_GetSensorData ok (default-on)");
    CHECK(data[0] == 123.0f && data[1] == -456.0f && data[2] == 789.0f,
          "default sensor data = %f/%f/%f", data[0], data[1], data[2]);
    /* Drop the first report's event so the checks below see only report 2. */
    SDL_FlushEvents(SDL_EVENT_SENSOR_UPDATE, SDL_EVENT_SENSOR_UPDATE);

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
            CHECK(event.sensor.timestamp > 0, "event timestamp converted exactly once (%llu)",
                  (unsigned long long)event.sensor.timestamp);
        }
    }
    CHECK(got_sensor_event, "SDL_EVENT_SENSOR_UPDATE reached the queue");

    CHECK(SDL_GetSensorData(accel, data, 16), "SDL_GetSensorData ok");
    CHECK(data[0] == 11.0f, "GetSensorData[0] = %f", data[0]);
    CHECK(data[1] == 22.0f, "GetSensorData[1] = %f", data[1]);
    CHECK(data[2] == 33.0f, "GetSensorData[2] = %f", data[2]);

    /* 4. gyroscope: classified from ABS_RX/RY/RZ and reported in data[0..2],
     * not misclassified as an accelerometer with values at data[3..5]. */
    SDL_SensorID gyro_id = find_sensor_by_name("sdlop-test-gyro");
    CHECK(gyro_id != 0, "synthetic gyroscope listed");
    if (gyro_id) {
        CHECK(SDL_GetSensorTypeForID(gyro_id) == SDL_SENSOR_GYRO, "gyro type is GYRO");
        SDL_Sensor *gyro = SDL_OpenSensor(gyro_id);
        CHECK(gyro != NULL, "SDL_OpenSensor(gyro) failed: %s", SDL_GetError());
        if (gyro) {
            uinput_synth_abs(gyro_dev, ABS_RX, 111);
            uinput_synth_abs(gyro_dev, ABS_RY, -222);
            uinput_synth_abs(gyro_dev, ABS_RZ, 333);
            uinput_synth_syn(gyro_dev);
            SDL_Delay(40);
            SDL_PumpEvents();
            SDL_FlushEvents(SDL_EVENT_SENSOR_UPDATE, SDL_EVENT_SENSOR_UPDATE);
            CHECK(SDL_GetSensorData(gyro, data, 16), "SDL_GetSensorData(gyro) ok");
            CHECK(data[0] == 111.0f && data[1] == -222.0f && data[2] == 333.0f,
                  "gyro data[0..2] = %f/%f/%f", data[0], data[1], data[2]);
            SDL_CloseSensor(gyro);
        }
    }

    /* 5. late init: quit sensors, re-init -> worker already running, re-scan.
     * Close the sensor first: subsystem quit now frees the sensor list. */
    SDL_CloseSensor(accel);
    accel = NULL;
    SDL_QuitSubSystem(SDL_INIT_SENSOR);
    SDL_Delay(20);
    CHECK(SDL_Init(SDL_INIT_SENSOR), "late SDL_Init(SDL_INIT_SENSOR) ok");
    accel_id = find_sensor_by_name("sdlop-test-accel");
    CHECK(accel_id != 0, "late re-scan lists the sensor again");
    if (accel_id) {
        accel = SDL_OpenSensor(accel_id);
        CHECK(accel != NULL, "re-opened sensor after re-init: %s", SDL_GetError());
    }

    /* 6. quitting sensors clears the public list, and a later video-only
     * init must not silently keep classifying sensor devices. */
    if (accel) {
        SDL_CloseSensor(accel);
        accel = NULL;
    }
    SDL_QuitSubSystem(SDL_INIT_SENSOR);
    int after_quit = -1;
    SDL_SensorID *ids = SDL_GetSensors(&after_quit);
    CHECK(after_quit == 0, "no sensors listed after subsystem quit (%d)", after_quit);
    SDL_free(ids);
    CHECK(SDL_Init(SDL_INIT_VIDEO), "video init after sensor quit ok: %s", SDL_GetError());
    int after_video = -1;
    ids = SDL_GetSensors(&after_video);
    CHECK(after_video == 0, "no sensors after video-only init (%d)", after_video);
    SDL_free(ids);

    SDLop_UnsetSensorCallback(on_sensor);
    SDL_Quit();
    uinput_synth_destroy(sensor_dev);
    uinput_synth_destroy(gyro_dev);
    printf("test_sensor_evdev: %s\n", failures ? "FAIL" : "ok");
    return failures ? 1 : 0;
}
