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

/* Can this desktop give a window the foreground?
 *
 * This is the precondition the driver itself needs: WM_SETCURSOR only arrives
 * while the desktop tracks a window as active, and SetCapture is dropped for a
 * window the desktop never activates. So "did SetForegroundWindow take" is
 * exactly the question "will the cursor and capture tests mean anything here".
 *
 * GitHub's windows-latest is Session 0 with no interactive input desktop:
 * there is a mouse, SetCursor() works in isolation, and yet no window ever
 * becomes active - so the driver never receives WM_SETCURSOR and every cursor
 * assertion reads the untouched desktop cursor. */
static bool win32_test_can_foreground(HWND hwnd)
{
    int tries;
    if (!hwnd) {
        return false;
    }
    for (tries = 0; tries < 50 && GetForegroundWindow() != hwnd; tries++) {
        SetForegroundWindow(hwnd);
        SDL_PumpEvents();
        SDL_Delay(10);
    }
    return GetForegroundWindow() == hwnd;
}

#endif /* SDLOP_WIN32_TESTENV_H */
