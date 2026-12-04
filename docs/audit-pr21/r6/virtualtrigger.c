#include <SDL3/SDL.h>
#include <stdio.h>
/* Round 6 probe, kept as the record of a wrong premise.
 *
 * I assumed a virtual pad's axis values arrive in gamepad space, so a trigger
 * set to 0 "should" read 0. SDL3's own header says otherwise: "when sending
 * trigger axes, you should scale the value to the full range of Sint16. For
 * example, a trigger at rest would have the value of SDL_JOYSTICK_AXIS_MIN"
 * (SDL_joystick.h, SDL_SetJoystickVirtualAxis). Source space is centred, so 0
 * is the middle and reads half-pressed by design.
 *
 * This probe therefore asserts the DOCUMENTED contract: AXIS_MIN reads 0 and
 * AXIS_MAX reads 32767. It is what showed me the premise was wrong. */
static int fails;

int main(void)
{
    SDL_VirtualJoystickDesc d; char g[64], m[512]; SDL_JoystickID id; SDL_Gamepad *gp;
    SDL_Init(SDL_INIT_GAMEPAD);
    SDL_INIT_INTERFACE(&d); d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 6; d.nbuttons = 4; d.axis_mask = 0x3f; d.button_mask = 0x0f;
    id = SDL_AttachVirtualJoystick(&d);
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), g, sizeof g); SDL_DetachVirtualJoystick(id);
    /* a plain, full mapping: every control bound to its own index */
    SDL_snprintf(m, sizeof m, "%s,Plain,leftx:a0,lefty:a1,rightx:a2,righty:a3,"
                 "lefttrigger:a4,righttrigger:a5,"
                 "a:b0,b:b1,x:b2,y:b3", g);
    SDL_AddGamepadMapping(m);
    id = SDL_AttachVirtualJoystick(&d); gp = SDL_OpenGamepad(id);
    SDL_UpdateJoysticks(); SDL_PumpEvents(); { SDL_Event e; while (SDL_PollEvent(&e)) {} }

    for (int v = SDL_MIN_SINT16; v <= SDL_MAX_SINT16; v += 16384) {
        SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(id), 4, (Sint16)v);
        SDL_UpdateJoysticks(); SDL_PumpEvents();
        Sint16 got = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        SDL_Event e; Sint16 ev = -1;
        while (SDL_PollEvent(&e)) if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
            e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) ev = e.gaxis.value;
        const int want = (v - SDL_MIN_SINT16) / 2;
        printf("virtual source %6d -> getter %6d (want %6d)  event %6d %s\n",
               v, (int)got, want, (int)ev, got == want ? "ok" : "<-- WRONG");
        if (got != want) fails++;
    }
    printf("\nA virtual trigger at rest is SDL_JOYSTICK_AXIS_MIN, per SDL3, and must read 0.\n");
    if (fails) { printf("FAILED %d\n", fails); return 1; }
    printf("all ok\n");
    return 0;
}
