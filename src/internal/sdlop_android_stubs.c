/*
  SDLop - raw-input / sensor entry points for a platform that has neither.

  SDLop_PollRawEvents(), SDLop_RegisterRawEventCallback(), the stats counters and
  the sensor callbacks are declared in SDL3/SDLop.h unconditionally, and the
  shared library's version script (tools/sdlop.sym) requires every one of them to
  be defined. On Linux they live in src/internal/sdlop_evdev.c and on Win32 in
  src/internal/sdlop_rawinput_win32.c; Android has no implementation yet, so
  without this file the Android shared library fails to link with eight
  "version script assignment ... symbol not defined" errors.

  Everything here reports "not available" rather than pretending to work:

    - SDLop_RawInputAvailable() is false, so nothing is expected to poll.
    - SDLop_PollRawEvents() returns 0 (no events), not an error: callers treat
      the count as "events drained", and the two implementations return 0 for
      an empty ring too.
    - Registering a callback succeeds and does nothing -- matching the contract
      that registration is not a capability probe; SDLop_RawInputAvailable() is.
    - The stat counters stay at zero.

  This is a placeholder for phase 5, where the Android backend will feed the
  same API from InputDevice/InputManager. It exists now so the Android build is
  usable rather than merely compilable.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include "sdlop_internal.h"

#if defined(SDLOP_PLATFORM_ANDROID)

#include <SDL3/SDL_error.h>

bool SDLop_RegisterRawEventCallback(SDLop_RawEventCallback cb, void *userdata)
{
    /* No device stream to attach to yet. Null is the documented "clear"
     * argument, so it is accepted the same way the real backends accept it. */
    (void)cb;
    (void)userdata;
    return true;
}

void SDLop_UnregisterRawEventCallback(SDLop_RawEventCallback cb)
{
    (void)cb;
}

int SDLop_PollRawEvents(SDLop_RawEvent *events, int max_events)
{
    /* Nothing produces raw events on this platform yet. A ring with nothing in
     * it returns 0, so callers cannot tell -- and do not need to. */
    (void)events;
    (void)max_events;
    return 0;
}

bool SDLop_RawInputAvailable(void)
{
    return false;
}

Uint64 SDLop_GetRawEventCount(void)
{
    return 0;
}

bool SDLop_GetRawInputStats(SDLop_RawInputStats *stats)
{
    if (!stats) {
        return SDL_SetError("stats is NULL");
    }
    /* The frozen v1 layout: version and size must be filled in, not left zero.
     * The evdev and Win32 implementations both do this, and callers use the
     * pair to detect a struct they do not understand. Zeroing alone passed
     * here at first and failed test_web's "frozen v1 layout" check -- the
     * counters being zero was correct, the header was not. */
    SDL_zerop(stats);
    stats->version = SDLOP_RAW_INPUT_STATS_VERSION;
    stats->size = sizeof(*stats);
    return true;
}

bool SDLop_SetSensorCallback(SDL_SensorID instance_id, SDLop_SensorCallback cb, void *userdata)
{
    (void)instance_id;
    (void)cb;
    (void)userdata;
    return SDL_SetError("sensors are not implemented on Android yet");
}

void SDLop_UnsetSensorCallback(SDLop_SensorCallback cb)
{
    (void)cb;
}

/* --- raw-input worker lifecycle -------------------------------------- *
 * SDL_keyboard.c and SDL_events.c call these whenever a raw-input backend is
 * compiled in. There is no worker on Android yet, so there is nothing to start,
 * stop or pump, and "no raw input" is the honest answer for the keyboard gate. */

bool SDLOP_RawInputInit(void)
{
    return true;
}

void SDLOP_RawInputQuit(void)
{
}

void SDLOP_RawInputPump(void)
{
}

void SDLOP_RawInputResetPointerFrame(void)
{
}

bool SDLOP_RawInputKeyboardAllowed(void)
{
    return false;
}

void SDLOP_SensorCallbacksQuit(void)
{
}

/* Key repeat is driven by the raw-input worker; with no worker there is no
 * repeat source, so the settings are accepted and remembered nowhere. The test
 * feed is a no-op for the same reason -- and on this platform there is no
 * worker to feed. */
void SDLOP_RawInputSetRepeatInfo(Uint32 delay_ms, Uint32 interval_ms)
{
    (void)delay_ms;
    (void)interval_ms;
}

void SDLOP_RawInputTestFeed(const SDLop_RawEvent *ev, bool winsys)
{
    (void)ev;
    (void)winsys;
}

int SDLOP_RawInputTestAddDevice(bool keyboard, bool pointer, bool absolute, int min_x, int max_x, int min_y, int max_y,
                                bool touch_is_left)
{
    /* No worker to add a fake device to. -1 is the documented "could not add"
     * result, so a test that calls this fails loudly instead of silently
     * measuring an empty ring and passing. */
    (void)keyboard;
    (void)pointer;
    (void)absolute;
    (void)min_x;
    (void)max_x;
    (void)min_y;
    (void)max_y;
    (void)touch_is_left;
    return -1;
}

/* --- evdev sensor hooks ---------------------------------------------- *
 * src/sensor/SDL_sensor.c drives its device list through these six getters
 * plus init/quit, wherever the "evdev" sensor path is compiled in. Android has
 * no readable evdev, so the list is empty: zero sensors, and the getters are
 * unreachable. Initialising to empty rather than failing keeps
 * SDL_Init(SDL_INIT_SENSOR) succeeding, which is what stock SDL3 does on a
 * device with no sensors. */

int SDLOP_EvdevSensorCount(void)
{
    return 0;
}

SDL_SensorType SDLOP_EvdevSensorType(int device_index)
{
    (void)device_index;
    return SDL_SENSOR_INVALID;
}

int SDLOP_EvdevSensorNonPortableType(int device_index)
{
    (void)device_index;
    return -1;
}

SDL_SensorID SDLOP_EvdevSensorInstanceID(int device_index)
{
    (void)device_index;
    return 0;
}

int SDLOP_EvdevSensorDeviceIndex(int device_index)
{
    return device_index;
}

const char *SDLOP_EvdevSensorName(int device_index)
{
    (void)device_index;
    return NULL;
}

void SDLOP_EvdevSensorsInit(void)
{
}

void SDLOP_EvdevSensorsQuit(void)
{
}

#endif /* SDLOP_PLATFORM_ANDROID */
