/*
  SDLop test: the browser's motion sensors.

  The web build has no device access of its own: a browser exposes motion only
  through DeviceMotionEvent, so the runtime listens for it (while a sensor is
  open) and hands one reading at a time to the library. This test is the other
  end of that contract:

  * under node there is no window at all, so SDL_INIT_SENSOR must still succeed
    and SDL_GetSensors() must report nothing - the reviewer-visible
    "Sensors found: 0" that used to be the whole story;
  * in a browser the page can deliver an accelerometer and a gyroscope, so both
    are enumerated, with their names and types;
  * a synthetic DeviceMotionEvent (dispatched with the runtime's JS hook) must
    arrive as SDL_EVENT_SENSOR_UPDATE with SDL3's numbers - which are not the raw
    DOM numbers - and the same values must show up in SDL_GetSensorData();
  * a sensor that is not open must not receive events;
  * the readings survive SDL_Quit()/SDL_Init().

  The numbers are the part worth pinning down, because the browser and SDL
  disagree on both unit and axis:

  * SDL_SENSOR_ACCEL is m/s^2 with the gravity part at exactly
    SDL_STANDARD_GRAVITY, while a browser reports whatever 1 g is on the device
    (9.81 in the synthetic event below). SDL3's emscripten backend derives the
    gravity vector as (accelerationIncludingGravity - acceleration) and rebuilds
    the reading as acceleration + gravity-normal * SDL_STANDARD_GRAVITY; the
    test uses values where that difference is visible.
  * SDL_SENSOR_GYRO is rad/s while rotationRate is degrees/second, and SDL3 maps
    rotationRateAlpha/Beta/Gamma onto x/y/z. Both halves are checked: 20/-30/10
    deg/s must come out as 0.3491/-0.5236/0.1745 rad/s on x/y/z.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <stdio.h>

#if defined(SDLOP_WEB)
#include "internal/sdlop_internal.h"
#include "video/web/sdlop_web_host.h"

static bool has_dom(void)
{
    return sdlop_host_available() != 0;
}

/* run JavaScript in the page (the test hook of the runtime) */
static void dispatch_js(const char *js)
{
    sdlop_host_eval(js);
}
#else
static bool has_dom(void)
{
    return false; /* a desktop test binary: no browser underneath */
}
static void dispatch_js(const char *js)
{
    (void)js;
}
#endif

static int failures = 0;

#define CHECK(cond, ...)                              \
    do {                                              \
        if (!(cond)) {                                \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                      \
            printf("\n");                             \
            failures++;                               \
        }                                             \
    } while (0)

#define LOGF(...) printf(__VA_ARGS__), printf("\n")

/* Drain the queue, keeping up to `max` sensor updates in `out`; returns how
 * many arrived (which may be more than were kept). */
static int pump_sensor_events(SDL_Event *out, int max)
{
    SDL_Event event;
    int seen = 0;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_SENSOR_UPDATE) {
            if (out && seen < max) {
                out[seen] = event;
            }
            seen++;
        }
    }
    return seen;
}

/* The event of one kind, or NULL. */
static const SDL_Event *event_for(const SDL_Event *events, int count, SDL_SensorID id)
{
    for (int i = 0; i < count; i++) {
        if (events[i].sensor.which == id) {
            return &events[i];
        }
    }
    return NULL;
}

static bool close_to(float value, double want)
{
    const double diff = (double)value - want;
    return diff < 0.001 && diff > -0.001;
}

/* One DeviceMotionEvent with values chosen so every axis is distinct and the
 * degrees->radians conversion is visible. */
/* A tilted device that is also being pushed: the linear acceleration is
 * (1, 2, 3) and the gravity vector is (6.6, 6.6, 0), which the page reports as
 * acceleration (1, 2, 3) + accelerationIncludingGravity (7.6, 8.6, 3).
 *
 * SDL3's emscripten backend rebuilds the reading as
 *   acceleration + (gravity / (|gx| + |gy| + |gz|)) * SDL_STANDARD_GRAVITY
 * = (1, 2, 3) + (0.5, 0.5, 0) * 9.80665
 * = (5.903325, 6.903325, 3)
 * which is visibly different from the raw DOM vector - that is the point of
 * using gravity that is neither axis-aligned nor a round 9.81. */
#define SYNTHETIC_MOTION_JS                                                                        \
    "window.dispatchEvent(new DeviceMotionEvent('devicemotion', {"                                 \
    "acceleration: {x: 1, y: 2, z: 3},"                                                            \
    "accelerationIncludingGravity: {x: 7.6, y: 8.6, z: 3},"                                        \
    "rotationRate: {alpha: 20, beta: -30, gamma: 10},"                                             \
    "interval: 16}))"

int main(void)
{
    const bool in_browser = has_dom();
    LOGF("test_web_sensor: environment = %s", in_browser ? "browser" : "node");

    if (!SDL_Init(SDL_INIT_SENSOR)) {
        CHECK(false, "SDL_Init(SDL_INIT_SENSOR): %s", SDL_GetError());
        LOGF("test_web_sensor: FAIL (%d checks)", failures);
        return 1;
    }

    int count = -1;
    SDL_SensorID *sensors = SDL_GetSensors(&count);
    LOGF("test_web_sensor: sensors found: %d", count);
    CHECK(count >= 0, "SDL_GetSensors count = %d", count);

    if (!in_browser) {
        /* no window, no DeviceMotionEvent: an empty list, like any session
         * with no sensors attached */
        CHECK(count == 0, "node reports %d sensors, want 0", count);
        CHECK(sensors != NULL && sensors[0] == 0, "an empty list, not NULL");
        SDL_free(sensors);
        SDL_Quit();
        LOGF("test_web_sensor: PASS (no motion source under node)");
        return failures ? 1 : 0;
    }

#if defined(SDLOP_WEB)
    CHECK(count == 2, "browser reports %d sensors, want an accelerometer and a gyroscope", count);
    if (count != 2) {
        SDL_free(sensors);
        SDL_Quit();
        LOGF("test_web_sensor: FAIL (%d checks)", failures);
        return 1;
    }

    SDL_SensorID accel_id = 0;
    SDL_SensorID gyro_id = 0;
    for (int i = 0; i < count; i++) {
        const SDL_SensorType type = SDL_GetSensorTypeForID(sensors[i]);
        if (type == SDL_SENSOR_ACCEL) {
            accel_id = sensors[i];
        } else if (type == SDL_SENSOR_GYRO) {
            gyro_id = sensors[i];
        }
    }
    SDL_free(sensors);

    CHECK(accel_id != 0, "an accelerometer is enumerated");
    CHECK(gyro_id != 0, "a gyroscope is enumerated");
    /* SDL3's emscripten backend names them plainly, and reports the sensor type
     * as the platform ("non-portable") type */
    CHECK(strcmp(SDL_GetSensorNameForID(accel_id), "Accelerometer") == 0,
          "accelerometer name is '%s'", SDL_GetSensorNameForID(accel_id));
    CHECK(strcmp(SDL_GetSensorNameForID(gyro_id), "Gyroscope") == 0,
          "gyroscope name is '%s'", SDL_GetSensorNameForID(gyro_id));
    CHECK(SDL_GetSensorNonPortableTypeForID(accel_id) == SDL_SENSOR_ACCEL,
          "the non-portable type is the sensor type (%d)", SDL_GetSensorNonPortableTypeForID(accel_id));

    /* --- accelerometer ------------------------------------------------- */
    SDL_Sensor *accel = SDL_OpenSensor(accel_id);
    CHECK(accel != NULL, "SDL_OpenSensor(accelerometer): %s", SDL_GetError());
    if (accel) {
        CHECK(SDL_GetSensorType(accel) == SDL_SENSOR_ACCEL, "opened sensor is an accelerometer");
        CHECK(SDL_GetSensorName(accel) != NULL, "an open sensor has a name");

        pump_sensor_events(NULL, 0); /* start from an empty queue */
        dispatch_js(SYNTHETIC_MOTION_JS);

        SDL_Event events[4];
        SDL_zeroa(events);
        int seen = pump_sensor_events(events, (int)SDL_arraysize(events));
        CHECK(seen == 1, "one reading produced %d sensor events, want 1", seen);
        const SDL_Event *event = event_for(events, SDL_min(seen, (int)SDL_arraysize(events)), accel_id);
        CHECK(event != NULL, "the event is for the accelerometer");
        if (event) {
            /* SDL3's arithmetic: linear acceleration + the gravity direction
             * scaled to SDL_STANDARD_GRAVITY (see SYNTHETIC_MOTION_JS) */
            const double half_g = SDL_STANDARD_GRAVITY / 2.0;
            CHECK(close_to(event->sensor.data[0], 1.0 + half_g),
                  "accel x = %f, want %f", event->sensor.data[0], 1.0 + half_g);
            CHECK(close_to(event->sensor.data[1], 2.0 + half_g),
                  "accel y = %f, want %f", event->sensor.data[1], 2.0 + half_g);
            CHECK(close_to(event->sensor.data[2], 3.0), "accel z = %f, want 3.0 (no gravity on z)",
                  event->sensor.data[2]);
            CHECK(event->sensor.sensor_timestamp > 0, "the reading carries the page's timestamp");
            LOGF("test_web_sensor: accel reading %.2f %.2f %.2f m/s^2",
                 event->sensor.data[0], event->sensor.data[1], event->sensor.data[2]);
        }

        float data[3] = { 0, 0, 0 };
        CHECK(SDL_GetSensorData(accel, data, 3), "SDL_GetSensorData: %s", SDL_GetError());
        CHECK(close_to(data[0], 1.0 + SDL_STANDARD_GRAVITY / 2.0) && close_to(data[2], 3.0),
              "SDL_GetSensorData returns the last reading (%.2f %.2f %.2f)", data[0], data[1], data[2]);
    }

    /* --- gyroscope ----------------------------------------------------- */
    SDL_Sensor *gyro = SDL_OpenSensor(gyro_id);
    CHECK(gyro != NULL, "SDL_OpenSensor(gyroscope): %s", SDL_GetError());
    if (gyro) {
        pump_sensor_events(NULL, 0);
        dispatch_js(SYNTHETIC_MOTION_JS);

        SDL_Event events[4];
        SDL_zeroa(events);
        int seen = pump_sensor_events(events, (int)SDL_arraysize(events));
        /* the accelerometer is open too: one reading, one event per kind */
        CHECK(seen == 2, "with both sensors open one reading produced %d events, want 2", seen);
        const SDL_Event *gyro_event = event_for(events, SDL_min(seen, (int)SDL_arraysize(events)), gyro_id);
        CHECK(gyro_event != NULL, "one of the two events is the gyroscope's");
        if (gyro_event) {
            /* SDL3 maps rotationRateAlpha/Beta/Gamma onto x/y/z and converts
             * degrees to radians: 20 / -30 / 10 deg/s */
            const double to_rad = SDL_PI_D / 180.0;
            CHECK(close_to(gyro_event->sensor.data[0], 20.0 * to_rad),
                  "gyro x = %f, want %f (alpha = 20 deg/s)", gyro_event->sensor.data[0], 20.0 * to_rad);
            CHECK(close_to(gyro_event->sensor.data[1], -30.0 * to_rad),
                  "gyro y = %f, want %f (beta = -30 deg/s)", gyro_event->sensor.data[1], -30.0 * to_rad);
            CHECK(close_to(gyro_event->sensor.data[2], 10.0 * to_rad),
                  "gyro z = %f, want %f (gamma = 10 deg/s)", gyro_event->sensor.data[2], 10.0 * to_rad);
            LOGF("test_web_sensor: gyro reading %.4f %.4f %.4f rad/s",
                 gyro_event->sensor.data[0], gyro_event->sensor.data[1], gyro_event->sensor.data[2]);
        }
        CHECK(event_for(events, SDL_min(seen, (int)SDL_arraysize(events)), accel_id) != NULL,
              "and the other is the accelerometer's");
    }

    if (accel) {
        SDL_CloseSensor(accel);
    }
    if (gyro) {
        SDL_CloseSensor(gyro);
    }

    /* --- a closed sensor hears nothing -------------------------------- */
    dispatch_js(SYNTHETIC_MOTION_JS);
    {
        SDL_Event events[4];
        SDL_zeroa(events);
        const int seen = pump_sensor_events(events, (int)SDL_arraysize(events));
        CHECK(seen == 0, "a reading after closing every sensor produced %d events, want 0", seen);
    }

    /* --- SDL_Quit() and back: the backend has to be re-usable ---------- */
    SDL_Quit();
    CHECK(SDL_Init(SDL_INIT_SENSOR), "SDL_Init after SDL_Quit: %s", SDL_GetError());
    int again = -1;
    SDL_SensorID *ids = SDL_GetSensors(&again);
    CHECK(again == 2, "a re-init still reports 2 sensors (%d)", again);
    SDL_free(ids);
    SDL_Sensor *reopened = SDL_OpenSensor(accel_id);
    CHECK(reopened != NULL, "the accelerometer opens again: %s", SDL_GetError());
    if (reopened) {
        pump_sensor_events(NULL, 0);
        dispatch_js(SYNTHETIC_MOTION_JS);
        SDL_Event events[4];
        SDL_zeroa(events);
        const int seen = pump_sensor_events(events, (int)SDL_arraysize(events));
        CHECK(seen == 1, "the re-opened sensor delivers %d events, want 1", seen);
        const SDL_Event *event = event_for(events, SDL_min(seen, (int)SDL_arraysize(events)), accel_id);
        CHECK(event != NULL && close_to(event->sensor.data[2], 3.0),
              "and the reading is the one the page sent");
        SDL_CloseSensor(reopened);
    }
    SDL_Quit();

    if (failures) {
        LOGF("test_web_sensor: FAIL (%d checks)", failures);
        return 1;
    }
    LOGF("test_web_sensor: PASS");
    return 0;
#else
    SDL_free(sensors);
    SDL_Quit();
    LOGF("test_web_sensor: PASS (not a web build)");
    return failures ? 1 : 0;
#endif
}
