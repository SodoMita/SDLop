#include <SDL3/SDL.h>
#include <stdio.h>
static SDL_JoystickID g;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

int main(void)
{
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 4; d.nbuttons = 8; d.nhats = 1; d.axis_mask = 0x0f; d.button_mask = 0xff;

    g = SDL_AttachVirtualJoystick(&d);
    char guids[64];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(g), guids, sizeof(guids));
    SDL_DetachVirtualJoystick(g);

    char m[512];
    /* lefttrigger driven by button 2. Everything else left to defaults. */
    SDL_snprintf(m, sizeof(m), "%s,Dup Pad,leftx:a0,lefty:a1,lefttrigger:b2,a:b0", guids);
    SDL_AddGamepadMapping(m);

    g = SDL_AttachVirtualJoystick(&d);
    SDL_Gamepad *gp = SDL_OpenGamepad(g);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    { SDL_Event e; while (SDL_PollEvent(&e)) {} }

    /* Press a button that is NOT the trigger source. No LEFTRIGGER event
     * should be emitted: the trigger value did not change. */
    SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(g), 0, true);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    int trig = 0; SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) trig++;
    CHECK(trig == 0, "pressing an unrelated button must not emit LEFTRIGGER motion (got %d)", trig);

    /* Now press again the same unrelated button (already down -> no change at
     * all) three more times via axis motion on another axis. */
    trig = 0;
    for (int i = 0; i < 3; ++i) {
        SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(g), 0, (Sint16)(1000 * (i + 1)));
        SDL_UpdateJoysticks(); SDL_PumpEvents();
        while (SDL_PollEvent(&e))
            if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) trig++;
    }
    CHECK(trig == 0, "moving an unrelated axis must not emit LEFTRIGGER motion (got %d)", trig);

    SDL_CloseGamepad(gp); SDL_DetachVirtualJoystick(g); SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
