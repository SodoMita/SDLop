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
    d.naxes = 2; d.nbuttons = 4; d.nhats = 1; d.axis_mask = 0x03; d.button_mask = 0x0f;

    SDL_JoystickID g = SDL_AttachVirtualJoystick(&d);
    char guids[64];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(g), guids, sizeof(guids));
    SDL_DetachVirtualJoystick(g);

    /* Bind DPAD_UP to hat DOWN (h0.4; the hat direction is an SDL_HAT_* bit:
     * 1 up, 2 right, 4 down, 8 left). A mapping that is honoured makes
     * hat-down produce DPAD_UP; the built-in dpad path makes hat-up do it
     * instead, which is exactly the divergence this probe measures. */
    char m[512];
    SDL_snprintf(m, sizeof(m), "%s,hat Pad,leftx:a0,lefty:a1,a:b0,dpup:h0.4", guids);
    CHECK(SDL_AddGamepadMapping(m) == 1, "mapping accepted");

    g = SDL_AttachVirtualJoystick(&d);
    SDL_Gamepad *gp = SDL_OpenGamepad(g);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    { SDL_Event e; while (SDL_PollEvent(&e)) {} }

    printf("HasButton(DPAD_UP) = %d\n", SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP));

    int up_on_hat_up = 0, up_on_hat_down = 0;
    SDL_SetJoystickVirtualHat(SDL_GetJoystickFromID(g), 0, SDL_HAT_UP);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    { SDL_Event e; while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP) up_on_hat_up++; }
    SDL_SetJoystickVirtualHat(SDL_GetJoystickFromID(g), 0, SDL_HAT_DOWN);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    { SDL_Event e; while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP) up_on_hat_down++; }

    printf("DPAD_UP down events: hat-up=%d hat-down=%d\n", up_on_hat_up, up_on_hat_down);
    printf("GetButton(DPAD_UP) with hat DOWN = %d\n", SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP));
    CHECK(up_on_hat_down > 0, "with dpup:h0.4, hat-down must raise DPAD_UP");
    CHECK(up_on_hat_up == 0, "with dpup:h0.4, hat-up must not raise DPAD_UP");

    SDL_CloseGamepad(gp); SDL_DetachVirtualJoystick(g); SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
