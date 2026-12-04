/* Round 4 probe: a button bound to an *axis* ("a:a1") must emit gamepad button
 * events, once per edge.
 *
 * docs/audit-pr21/r3/transforms.c asserted only that SDL_GetGamepadButton()
 * answered correctly after PumpEvents(), which passes on 3b86287 even though no
 * event was ever delivered. This probe counts the events instead.
 */
#include <SDL3/SDL.h>
#include <stdio.h>
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

static int down_up(SDL_JoystickID g, int *ups)
{
    int n = 0;
    SDL_Event e;
    *ups = 0;
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    while (SDL_PollEvent(&e)) {
        if (e.gbutton.button != SDL_GAMEPAD_BUTTON_SOUTH) {
            continue;
        }
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) n++;
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) (*ups)++;
    }
    return n;
}

int main(void)
{
    SDL_VirtualJoystickDesc d;
    char guids[64], m[512];
    SDL_JoystickID g;
    SDL_Gamepad *gp;
    SDL_Joystick *j;
    int downs, ups;

    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 2; d.nbuttons = 2;
    d.axis_mask = 0x03; d.button_mask = 0x03;

    g = SDL_AttachVirtualJoystick(&d);
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(g), guids, sizeof(guids));
    SDL_DetachVirtualJoystick(g);

    /* Axis 1 drives SOUTH; axis 0 drives nothing interesting. */
    SDL_snprintf(m, sizeof(m), "%s,axis button Pad,a:a1,b:b0", guids);
    CHECK(SDL_AddGamepadMapping(m) >= 0, "mapping accepted");

    g = SDL_AttachVirtualJoystick(&d);
    gp = SDL_OpenGamepad(g);
    j = SDL_GetJoystickFromID(g);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    { SDL_Event e; while (SDL_PollEvent(&e)) {} }

    CHECK(SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_SOUTH), "SOUTH is present");

    SDL_SetJoystickVirtualAxis(j, 1, 20000);
    downs = down_up(g, &ups);
    CHECK(downs == 1, "axis crossing into positive must emit exactly one SOUTH down (got %d)", downs);
    CHECK(SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_SOUTH), "getter agrees SOUTH is held");

    /* Still positive: no new edge. */
    SDL_SetJoystickVirtualAxis(j, 1, 30000);
    downs = down_up(g, &ups);
    CHECK(downs == 0, "a further positive move must not repeat SOUTH down (got %d)", downs);

    SDL_SetJoystickVirtualAxis(j, 1, 0);
    downs = down_up(g, &ups);
    CHECK(downs == 0 && ups == 1, "returning to centre must emit exactly one SOUTH up (got %d down, %d up)", downs, ups);
    CHECK(!SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_SOUTH), "getter agrees SOUTH is released");

    SDL_SetJoystickVirtualAxis(j, 1, -20000);
    downs = down_up(g, &ups);
    CHECK(downs == 0 && ups == 0, "a negative move is not a press (got %d down, %d up)", downs, ups);

    SDL_CloseGamepad(gp);
    SDL_DetachVirtualJoystick(g);
    SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
