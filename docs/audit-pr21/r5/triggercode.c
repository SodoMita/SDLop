/* Round 5 probe: the evdev trigger transform is applied by axis *index*, so it
 * hits axes that are not triggers.
 *
 * sdloP_gamepad_axis_value() decides "this is an evdev trigger" by looking at
 * joystick->axis_codes[axis] and comparing it to ABS_Z / ABS_RZ. That is right
 * for an evdev device, where the code is the kernel's. It is wrong for the two
 * paths that fabricate codes: a virtual pad and the hidraw transport both set
 * desc.identity_codes, so "axis N" gets code N. ABS_Z is 2 and ABS_RZ is 5, and
 * on a six-axis pad those are the indices the RIGHT STICK occupies.
 *
 * Consequences, both reproduced below:
 *   - a stick axis at index 2 or 5 is squashed from -32768..32767 to 0..32767,
 *     so it cannot report negative at all: source -30000 reads 1384.
 *   - the two triggers disagree with each other, because of the six axes only
 *     index 5 happens to be ABS_RZ: the same source value reads 0 / 16384 on
 *     LEFT_TRIGGER and 16384 / 24576 on RIGHT_TRIGGER.
 *
 * Neither shows up when every transform is tested through an evdev/uinput pad,
 * which is how tests/test_gamepad_sensors.c tests them.
 */
#include <SDL3/SDL.h>
#include <stdio.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

typedef struct Fixture {
    SDL_VirtualJoystickDesc desc;
    char guid[64];
    SDL_JoystickID id;
    SDL_Gamepad *gp;
} Fixture;

static void open_pad(Fixture *f, int naxes, const char *bindings)
{
    char mapping[1024];
    SDL_Event ev;

    memset(f, 0, sizeof(*f));
    SDL_INIT_INTERFACE(&f->desc);
    f->desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    f->desc.naxes = naxes;
    f->desc.nbuttons = 2;
    f->desc.axis_mask = (Uint32)((1u << naxes) - 1u);
    f->desc.button_mask = 0x03;

    f->id = SDL_AttachVirtualJoystick(&f->desc);
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(f->id), f->guid, sizeof(f->guid));
    SDL_DetachVirtualJoystick(f->id);

    SDL_snprintf(mapping, sizeof(mapping), "%s,Trigger Code,%s", f->guid, bindings);
    SDL_AddGamepadMapping(mapping);

    f->id = SDL_AttachVirtualJoystick(&f->desc);
    f->gp = SDL_OpenGamepad(f->id);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    while (SDL_PollEvent(&ev)) { }
}

static void set_axis(Fixture *f, int axis, Sint16 value)
{
    SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(f->id), axis, value);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
}

int main(void)
{
    Fixture f;
    Sint16 v;

    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 77;
    }

    /* --- a stick on axis 2, whose fabricated code is ABS_Z --- */
    open_pad(&f, 6, "leftx:a0,lefty:a1,rightx:a2,righty:a3,a:b0,b:b1");
    set_axis(&f, 2, 20000);
    v = SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_RIGHTX);
    CHECK(v == 20000, "rightx:a2 must report +20000, got %d", (int)v);
    set_axis(&f, 2, -20000);
    v = SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_RIGHTX);
    CHECK(v == -20000, "rightx:a2 must report -20000 (a stick has a negative side), got %d", (int)v);
    SDL_CloseGamepad(f.gp);
    SDL_DetachVirtualJoystick(f.id);

    /* --- the two triggers must not disagree --- */
    open_pad(&f, 6, "leftx:a0,lefty:a1,rightx:a2,righty:a3,lefttrigger:a4,righttrigger:a5");
    set_axis(&f, 4, 0);
    set_axis(&f, 5, 0);
    {
        const Sint16 left = SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        const Sint16 right = SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        CHECK(left == right,
              "with both trigger sources at rest the two triggers must agree, got LEFT=%d RIGHT=%d",
              (int)left, (int)right);
    }
    set_axis(&f, 4, 16384);
    set_axis(&f, 5, 16384);
    {
        const Sint16 left = SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        const Sint16 right = SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        CHECK(left == right,
              "the same source value on both triggers must read the same, got LEFT=%d RIGHT=%d",
              (int)left, (int)right);
    }
    SDL_CloseGamepad(f.gp);
    SDL_DetachVirtualJoystick(f.id);

    SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
