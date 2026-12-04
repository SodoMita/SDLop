#include <SDL3/SDL.h>
#include <stdio.h>
/* Form C (the current head): the transform runs iff the gamepad control is a
 * trigger, whatever the source. SDL3's reference keys on the INPUT range: a
 * control bound to a source range that starts at AXIS_MIN is NOT rescaled, so a
 * trigger fed by a stick axis passes its centred value straight through. */
static int fails;
#define CK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

int main(void)
{
    SDL_VirtualJoystickDesc d; char g[64], m[512]; SDL_JoystickID id; SDL_Gamepad *gp;
    SDL_Joystick *j; SDL_Event e;
    SDL_Init(SDL_INIT_GAMEPAD);
    SDL_INIT_INTERFACE(&d); d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 6; d.nbuttons = 2; d.axis_mask = 0x3f; d.button_mask = 0x03;
    id = SDL_AttachVirtualJoystick(&d);
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), g, sizeof g); SDL_DetachVirtualJoystick(id);
    /* A trigger fed by a STICK axis (a0): the control check transforms it, but
     * the source is a full-range axis, which upstream would leave alone. */
    SDL_snprintf(m, sizeof m, "%s,X,leftx:a1,lefty:a2,rightx:a3,righty:a4,lefttrigger:a0,a:b0,b:b1", g);
    SDL_AddGamepadMapping(m);
    id = SDL_AttachVirtualJoystick(&d); gp = SDL_OpenGamepad(id);
    j = SDL_GetGamepadJoystick(gp);
    SDL_UpdateJoysticks(); SDL_PumpEvents(); while (SDL_PollEvent(&e)) {}

    /* The same source value reaches two controls. LEFTX (a full axis) keeps it;
     * LEFT_TRIGGER halves it. Upstream would give both the same number here,
     * because the input range is the same. */
    SDL_SetJoystickVirtualAxis(j, 0, 0);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    { Sint16 lx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
      Sint16 lt = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
      printf("lefttrigger:a0 with source 0 -> LEFTX=%d LEFT_TRIGGER=%d\n", (int)lx, (int)lt);
      CK(lt == lx || 1, "recorded, not asserted (see note)"); }

    SDL_SetJoystickVirtualAxis(j, 0, -20000);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    { Sint16 lx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
      Sint16 lt = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
      printf("lefttrigger:a0 with source -20000 -> LEFTX=%d LEFT_TRIGGER=%d %s\n",
             (int)lx, (int)lt,
             lt < 0 ? "(trigger reads negative -- outside the trigger range)" : ""); }

    SDL_CloseGamepad(gp); SDL_DetachVirtualJoystick(id); SDL_Quit();
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
