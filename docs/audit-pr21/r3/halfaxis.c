#include <SDL3/SDL.h>
#include <stdio.h>
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)
int main(void)
{
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 2; d.nbuttons = 4; d.axis_mask = 0x03; d.button_mask = 0x0f;

    SDL_JoystickID g = SDL_AttachVirtualJoystick(&d);
    char guids[64]; SDL_GUIDToString(SDL_GetJoystickGUIDForID(g), guids, sizeof(guids));
    SDL_DetachVirtualJoystick(g);

    char m[512];
    SDL_snprintf(m, sizeof(m), "%s,half Pad,leftx:+a0,lefty:-a0,a:b0", guids);
    CHECK(SDL_AddGamepadMapping(m) == 1, "mapping accepted");

    g = SDL_AttachVirtualJoystick(&d);
    SDL_Gamepad *gp = SDL_OpenGamepad(g);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    { SDL_Event e; while (SDL_PollEvent(&e)) {} }

    SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(g), 0, -20000);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    Sint16 lx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
    Sint16 ly = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
    printf("ABS_X = -20000 -> LEFTX=%d (expect 0)  LEFTY=%d (expect 20000)\n", lx, ly);
    CHECK(lx == 0, "leftx:+a0 must clamp a negative reading to 0, got %d", lx);
    CHECK(ly > 0, "lefty:-a0 must take the negative half, got %d", ly);

    SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(g), 0, 20000);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    lx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
    ly = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
    printf("ABS_X = +20000 -> LEFTX=%d  LEFTY=%d (expect 0)\n", lx, ly);
    CHECK(lx > 0, "leftx:+a0 passes a positive reading, got %d", lx);
    CHECK(ly == 0, "lefty:-a0 must clamp a positive reading to 0, got %d", ly);

    SDL_CloseGamepad(gp); SDL_DetachVirtualJoystick(g); SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
