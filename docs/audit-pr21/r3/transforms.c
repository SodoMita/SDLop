#include <SDL3/SDL.h>
#include <stdio.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)
static SDL_JoystickID g_id;
static void set_axis(int a, Sint16 v) { SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(g_id), a, v); }
static void set_btn(int b, bool d) { SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(g_id), b, d); }
static void drain(void) { SDL_Event e; while (SDL_PollEvent(&e)) {} }
static int count_axis_events(int axis, Sint16 *last)
{
    int n = 0; SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.axis == axis) { n++; if (last) *last = e.gaxis.value; }
    return n;
}

int main(void)
{
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) { printf("init %s\n", SDL_GetError()); return 1; }

    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 4; d.nbuttons = 8; d.nhats = 1;
    d.axis_mask = 0x0f; d.button_mask = 0xff;

    /* Learn the GUID a virtual gamepad gets, then store the mapping before the
     * device exists: the refresh skips virtual devices on purpose, so a mapping
     * added after attach never reaches one. */
    g_id = SDL_AttachVirtualJoystick(&d);
    if (!g_id) { printf("attach %s\n", SDL_GetError()); return 1; }
    char guids[64];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(g_id), guids, sizeof(guids));
    SDL_DetachVirtualJoystick(g_id);
    printf("virtual gamepad GUID: %s\n", guids);

    char m[512];
    SDL_snprintf(m, sizeof(m), "%s,Transform Pad,leftx:a0~,lefty:+a1,lefttrigger:b2,dpup:h0.1,a:b0", guids);
    CHECK(SDL_AddGamepadMapping(m) == 1, "mapping accepted (%s)", SDL_GetError());

    g_id = SDL_AttachVirtualJoystick(&d);
    CHECK(g_id != 0, "re-attach (%s)", SDL_GetError());
    char guids2[64];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(g_id), guids2, sizeof(guids2));
    printf("re-attached GUID: %s\n", guids2);

    SDL_Gamepad *gp = SDL_OpenGamepad(g_id);
    CHECK(gp != NULL, "reopen as gamepad");
    if (!gp) return 1;

    SDL_UpdateJoysticks(); SDL_PumpEvents(); drain();
    set_axis(0, 10000); SDL_UpdateJoysticks(); SDL_PumpEvents();
    Sint16 last = 0; int n = count_axis_events(SDL_GAMEPAD_AXIS_LEFTX, &last);
    CHECK(n > 0, "inverted axis still emits (n=%d)", n);
    CHECK(last < 0, "leftx:a0~ must invert +10000 to negative, got %d", (int)last);
    CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX) < 0, "getter agrees: %d",
          (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX));

    drain();
    set_axis(1, -20000); SDL_UpdateJoysticks(); SDL_PumpEvents();
    n = count_axis_events(SDL_GAMEPAD_AXIS_LEFTY, &last);
    CHECK(n > 0, "half axis still emits (n=%d)", n);
    CHECK(last == 0, "lefty:+a1 must clamp negative to 0, got %d", (int)last);
    printf("     getter for the half axis while negative: %d\n", (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY));

    drain();
    set_btn(2, true); SDL_UpdateJoysticks(); SDL_PumpEvents();
    n = count_axis_events(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, &last);
    CHECK(n > 0, "button->axis emits an axis event (n=%d)", n);
    CHECK(last > 0, "lefttrigger:b2 held must deflect, got %d", (int)last);
    CHECK(SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER), "button-driven axis is present");
    CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 0, "getter agrees: %d",
          (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));

    {
        int saw = 0; SDL_Event e;
        drain();
        SDL_SetJoystickVirtualHat(SDL_GetJoystickFromID(g_id), 0, SDL_HAT_UP);
        SDL_UpdateJoysticks(); SDL_PumpEvents();
        while (SDL_PollEvent(&e))
            if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP) saw = 1;
        CHECK(saw, "hat->button: dpup down with the hat up");
        CHECK(SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP) != 0, "getter agrees for hat->button");
    }

    SDL_CloseGamepad(gp);
    SDL_DetachVirtualJoystick(g_id);
    SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
