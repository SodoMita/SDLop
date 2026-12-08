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

/* Can this desktop focus a window at all?
 *
 * The precondition the driver itself uses: win32_ShowCursor() returns early
 * when neither keyboard_focus nor mouse_focus is set, because there is no
 * window of ours to install a cursor on. So "did the library get focus" is
 * exactly the question "would a cursor or capture assertion mean anything
 * here".
 *
 * GetForegroundWindow() is not a substitute. GitHub's windows-latest runs in
 * Session 0, where it happily returns a handle while no window is really
 * active - the library never sees the focus messages, every cursor call is a
 * no-op, and the test reads an untouched desktop cursor. Ask the library.
 *
 * Tries to claim the foreground first, since focus is ambient and another
 * test's window may own it when ctest runs in parallel. */
static bool win32_test_can_focus(SDL_Window *window, HWND hwnd)
{
    int tries;
    if (!window) {
        return false;
    }
    for (tries = 0; tries < 50; tries++) {
        SDL_PumpEvents();
        if (SDL_GetKeyboardFocus() == window || SDL_GetMouseFocus() == window) {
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
