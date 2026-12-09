/*
  Helper for Win32 tests that depend on an interactive desktop.

  An SSH/Service session has a non-visible "Service-0x..." window station.
  SendInput cannot deliver mouse/keyboard input to a window there, so tests
  that inject input must skip rather than report a library failure. Wine's
  Xvfb-backed window station is visible, so CI keeps running them.
*/
#ifndef SDLOP_WIN32_TESTENV_H
#define SDLOP_WIN32_TESTENV_H

#include <stdbool.h>
#include <SDL3/SDL.h>
#include <windows.h>

/* USEROBJECTFLAGS has dwFlags on MSVC and Wine as well as MinGW. */
#define SDLOP_USEROBJECT_FLAGS(f) ((f).dwFlags)

static bool win32_test_interactive_desktop(void)
{
    HWINSTA station = GetProcessWindowStation();
    USEROBJECTFLAGS flags;
    DWORD needed = 0;
    if (!station || !GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), &needed)) {
        return false;
    }
    return (SDLOP_USEROBJECT_FLAGS(flags) & WSF_VISIBLE) != 0;
}

/* Is the pointer over one of this application's windows, with focus?
 *
 * This is the state the driver's cursor and capture paths need, and it is two
 * things, not one:
 *
 *   - focus, because win32_ShowCursor() returns early when neither
 *     keyboard_focus nor mouse_focus is set - there is no window of ours to
 *     install a cursor on;
 *   - the pointer over our window, because update_mouse_capture() captures
 *     only when sdlop.mouse_focus is set, and SDL_CaptureMouse() reports
 *     success while that update quietly does nothing.
 *
 * Both have to be true or the assertions are measuring the session rather than
 * the library. On GitHub's windows-latest (Session 0, no interactive input
 * desktop) no window ever really becomes active, so neither can be arranged
 * and the tests skip instead of blaming the driver.
 *
 * Focus is ambient and another test's window can own it when ctest runs in
 * parallel, so this nudges SetForegroundWindow while it polls. */
static bool win32_test_input_on_window(SDL_Window *window, HWND hwnd)
{
    int tries;
    if (!window) {
        return false;
    }
    for (tries = 0; tries < 50; tries++) {
        SDL_PumpEvents();
        if (SDL_GetMouseFocus() == window && SDL_GetKeyboardFocus() == window) {
            return true;
        }
        if (hwnd) {
            SetForegroundWindow(hwnd);
        }
        SDL_Delay(10);
    }
    return false;
}

#endif /* SDLOP_WIN32_TESTENV_H */
