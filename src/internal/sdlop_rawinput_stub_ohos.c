/*
  SDLop - HarmonyOS / OpenHarmony raw-input stub.

  HarmonyOS has no evdev for an application to read: the app sandbox has no
  /dev/input, the multimodal-input service owns the device nodes (and reads them
  through libinput itself), and injecting or sniffing events needs
  ohos.permission.INJECT_INPUT_EVENT, which is a system-level grant. So there is
  no raw-input worker on this platform, and this file supplies the same set of
  entry points the evdev worker (sdlop_evdev.c) and the Windows RawInput worker
  (sdlop_rawinput_win32.c) do - each one reporting "not available" rather than
  pretending, in the style of sdlop_dbus_stub_android.c.

  The consequence for applications, stated plainly because it is the one thing
  they have to know: SDLop's raw-input guarantees (unthrottled key repeat,
  sub-pixel relative motion, per-device event attribution, no window-system
  latency) are not available on HarmonyOS. Input comes from ArkUI's XComponent
  callbacks instead - see src/video/ohos/sdlop_ohos.c and docs/harmonyos-status.md.
  SDLop_RawInputAvailable() returning false is how an app detects that.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#if defined(__OHOS__)

#include "internal/sdlop_internal.h"

bool SDLOP_RawInputInit(void)
{
    /* Not a failure: the core treats "no raw worker" as the normal desktop
     * window-system case, and the video driver owns keyboard and mouse. */
    return true;
}

void SDLOP_RawInputQuit(void)
{
}

void SDLOP_RawInputPump(void)
{
}

bool SDLOP_RawInputIsSource(void)
{
    return false;
}

bool SDLOP_RawInputHasKeyboard(void)
{
    return false;
}

bool SDLOP_RawInputKeyboardAllowed(void)
{
    return false;
}

void SDLOP_RawInputAttachConsole(int console_fd)
{
    (void)console_fd;
}

void SDLOP_RawInputDetachConsole(void)
{
}

void SDLOP_RawInputResetPointerFrame(void)
{
}

void SDLOP_RawInputSetRepeatInfo(Uint32 delay_ms, Uint32 interval_ms)
{
    /* ArkUI drives auto-repeat itself and hands the repeat bit to
     * SDLOP_SendKeyboardKey(), so there is no rate to configure. */
    (void)delay_ms;
    (void)interval_ms;
}

bool SDLop_RegisterRawEventCallback(SDLop_RawEventCallback cb, void *userdata)
{
    (void)cb;
    (void)userdata;
    return SDL_SetError("SDLop raw input is not available on HarmonyOS: the app sandbox has no /dev/input "
                        "and input arrives through ArkUI's XComponent callbacks");
}

void SDLop_UnregisterRawEventCallback(SDLop_RawEventCallback cb)
{
    (void)cb;
}

/* SDLop_SetSensorCallback / SDLop_UnsetSensorCallback / SDLOP_SensorCallbacksQuit
 * are deliberately absent: src/sensor/SDL_sensor.c already provides the
 * "sensor callbacks are not supported on this platform" versions whenever
 * SDLOP_HAVE_EVDEV is 0, and defining them twice would be a link error. */

int SDLop_PollRawEvents(SDLop_RawEvent *events, int max_events)
{
    if (!events || max_events <= 0) {
        return -1;
    }
    return 0; /* an empty queue, not an error: callers loop on it */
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
        return SDL_InvalidParamError("stats");
    }
    SDL_zero(*stats);
    stats->version = SDLOP_RAW_INPUT_STATS_VERSION;
    stats->size = (Uint32)sizeof(*stats);
    return true;
}

/* Test-feed entry points (defined in sdlop_evdev_poll.c on evdev
 * platforms): they inject into a poll loop this platform does not have,
 * so there is nothing to feed. Defined anyway so the sdlop_internal.h
 * declarations stay unguarded and a tests-enabled OHOS build still links;
 * AddDevice fails exactly as the real one does with a full table. The
 * evdev frame tests cannot meaningfully run here either way. */
int SDLOP_RawInputTestAddDevice(bool keyboard, bool pointer, bool absolute, int min_x, int max_x, int min_y, int max_y,
                                bool touch_is_left)
{
    (void)keyboard; (void)pointer; (void)absolute;
    (void)min_x; (void)max_x; (void)min_y; (void)max_y;
    (void)touch_is_left;
    return -1;
}

void SDLOP_RawInputTestFeed(const SDLop_RawEvent *ev, bool winsys)
{
    (void)ev; (void)winsys;
}

#endif /* __OHOS__ */
