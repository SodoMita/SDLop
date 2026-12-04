/* Round 4 probe: a button bound to a hat direction must emit button events, and
 * an explicit binding must win over the built-in dpad table.
 *
 * Corrects docs/audit-pr21/r3/hatbutton.c, whose mapping said "dpup:h0.2" and
 * described 2 as DOWN. In SDL's mapping grammar the hat direction is a
 * SDL_HAT_* bit: h0.1 up, h0.2 right, h0.4 down, h0.8 left. So the r3 probe
 * actually bound DPAD_UP to hat RIGHT and then pressed DOWN, which is why it
 * reported "hat-down must raise DPAD_UP" failing. The underlying finding was
 * real, the fixture was not: this probe uses h0.4 (DOWN), where the built-in
 * table maps DOWN to DPAD_DOWN, so a DPAD_UP press can only come from the
 * mapping, and h0.1 (UP), where the built-in table would also fire and the
 * mapping must not produce a second event.
 */
#include <SDL3/SDL.h>
#include <stdio.h>
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

static int count_dpup_down(SDL_JoystickID g, SDL_Gamepad *gp, Uint8 hat, const char *label)
{
    int n = 0;
    SDL_Event e;
    SDL_SetJoystickVirtualHat(SDL_GetJoystickFromID(g), 0, hat);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP) {
            n++;
        }
    }
    printf("  [%s] DPAD_UP down events = %d\n", label, n);
    return n;
}

int main(void)
{
    SDL_VirtualJoystickDesc d;
    char guids[64], m[512];
    SDL_JoystickID g;
    SDL_Gamepad *gp;
    int on_down_hat, on_up_hat, on_right_hat;

    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 2; d.nbuttons = 4; d.nhats = 1;
    d.axis_mask = 0x03; d.button_mask = 0x0f;

    g = SDL_AttachVirtualJoystick(&d);
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(g), guids, sizeof(guids));
    SDL_DetachVirtualJoystick(g);

    /* h0.4 = hat DOWN feeds DPAD_UP; nothing else can. */
    SDL_snprintf(m, sizeof(m), "%s,hat Pad,leftx:a0,lefty:a1,a:b0,dpup:h0.4", guids);
    CHECK(SDL_AddGamepadMapping(m) == 1, "mapping accepted");

    g = SDL_AttachVirtualJoystick(&d);
    gp = SDL_OpenGamepad(g);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    { SDL_Event e; while (SDL_PollEvent(&e)) {} }

    CHECK(SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP), "DPAD_UP is present");
    on_down_hat = count_dpup_down(g, gp, SDL_HAT_DOWN, "hat DOWN");
    CHECK(on_down_hat == 1, "dpup:h0.4 with hat DOWN must emit exactly one DPAD_UP down (got %d)", on_down_hat);
    CHECK(SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP), "getter agrees DPAD_UP is held");

    { SDL_Event e; while (SDL_PollEvent(&e)) {} }
    on_up_hat = count_dpup_down(g, gp, SDL_HAT_UP, "hat UP");
    CHECK(on_up_hat == 0, "dpup:h0.4 with hat UP must not emit DPAD_UP (got %d)", on_up_hat);
    on_right_hat = count_dpup_down(g, gp, SDL_HAT_RIGHT, "hat RIGHT");
    CHECK(on_right_hat == 0, "dpup:h0.4 with hat RIGHT must not emit DPAD_UP (got %d)", on_right_hat);
    CHECK(!SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP), "getter agrees DPAD_UP is not held");

    SDL_CloseGamepad(gp);
    SDL_DetachVirtualJoystick(g);

    /* Second device: the built-in table already maps hat UP to DPAD_UP. An
     * explicit dpup:h0.1 must not make that arrive twice. Adding a mapping for
     * the same GUID returns 0 (it replaced the entry) rather than 1. */
    SDL_snprintf(m, sizeof(m), "%s,hat Pad2,leftx:a0,lefty:a1,a:b0,dpup:h0.1", guids);
    CHECK(SDL_AddGamepadMapping(m) >= 0, "second mapping accepted");
    g = SDL_AttachVirtualJoystick(&d);
    gp = SDL_OpenGamepad(g);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    { SDL_Event e; while (SDL_PollEvent(&e)) {} }
    on_up_hat = count_dpup_down(g, gp, SDL_HAT_UP, "dpup:h0.1 hat UP");
    CHECK(on_up_hat == 1, "dpup:h0.1 must emit DPAD_UP exactly once, not twice (got %d)", on_up_hat);

    SDL_CloseGamepad(gp);
    SDL_DetachVirtualJoystick(g);
    SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
