#include <SDL3/SDL.h>
#include <stdio.h>
static int fails;
#define CK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

/* Rounds an evdev-style value into one that lands exactly on the requested
 * output after the transform. */
static Sint16 to_source(Sint16 want) { return (Sint16)((int)want * 2 - 32768); }

int main(void)
{
    SDL_VirtualJoystickDesc d; char g[64], m[512]; SDL_JoystickID id; SDL_Gamepad *gp;
    SDL_Joystick *j; SDL_Event e;
    SDL_Init(SDL_INIT_GAMEPAD);
    SDL_INIT_INTERFACE(&d); d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 6; d.nbuttons = 2; d.axis_mask = 0x3f; d.button_mask = 0x03;
    id = SDL_AttachVirtualJoystick(&d);
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), g, sizeof g); SDL_DetachVirtualJoystick(id);
    SDL_snprintf(m, sizeof m, "%s,R,leftx:a0,lefty:a1,rightx:a2,righty:a3,lefttrigger:a4,righttrigger:a5", g);
    SDL_AddGamepadMapping(m);
    id = SDL_AttachVirtualJoystick(&d); gp = SDL_OpenGamepad(id);
    j = SDL_GetGamepadJoystick(gp);
    SDL_UpdateJoysticks(); SDL_PumpEvents(); while (SDL_PollEvent(&e)) {}

    /* A source of SDL_JOYSTICK_AXIS_MIN is what SDL3 documents as "released"
     * for a virtual trigger (SDL_joystick.h, SDL_SetJoystickVirtualAxis), and
     * must read 0. A source of 0 is the MIDDLE of the source range and reads
     * half-pressed; asserting 0 there was a mistake in an earlier version of
     * this probe, which assumed a virtual pad supplies 0..32767 directly. */
    SDL_SetJoystickVirtualAxis(j, 4, SDL_MIN_SINT16);
    SDL_SetJoystickVirtualAxis(j, 5, SDL_MIN_SINT16);
    SDL_UpdateJoysticks(); SDL_PumpEvents(); while (SDL_PollEvent(&e)) {}
    CK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) == 0,
       "a trigger source at rest (AXIS_MIN) reads 0, got %d",
       (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
    CK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) == 0,
       "and so does the other one, got %d",
       (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));

    /* The two triggers must agree with each other at every point -- round 5's
     * second symptom was a right trigger that rested half-pressed while the
     * left sat at 0. */
    { Sint16 l = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
      Sint16 r = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
      CK(l == r, "the two triggers agree at rest (LEFT=%d RIGHT=%d)", (int)l, (int)r); }

    /* Sweep the whole trigger range and see whether the event path and the
     * getter agree at every point. */
    { int mismatches = 0, checked = 0;
      for (int want = 0; want <= 32767; want += 8192) {
          Sint16 src = to_source((Sint16)want);
          Sint16 ev = -1;
          int seen = 0;
          SDL_SetJoystickVirtualAxis(j, 4, src);
          SDL_UpdateJoysticks(); SDL_PumpEvents();
          while (SDL_PollEvent(&e)) if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
              e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) { ev = e.gaxis.value; seen = 1; }
          { Sint16 got = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
            checked++;
            if (seen && got != ev) {
                mismatches++;
                printf("   mismatch at want=%d: event %d getter %d\n", want, (int)ev, (int)got);
            } }
      }
      CK(mismatches == 0, "event and getter agree across the trigger range (%d points, %d mismatches)",
         checked, mismatches); }
    SDL_CloseGamepad(gp); SDL_DetachVirtualJoystick(id);
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
