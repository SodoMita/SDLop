#include <SDL3/SDL.h>
#include <stdio.h>
/* Does a re-attach reuse the instance id? If not, a gamepad handle opened before
 * a re-attach refers to a dead joystick, and "getter disagrees with event" can
 * just mean "you are asking the wrong object". */
int main(void)
{
    SDL_VirtualJoystickDesc d; SDL_JoystickID a, b; SDL_Gamepad *gp; SDL_Event e;
    SDL_Init(SDL_INIT_GAMEPAD);
    SDL_INIT_INTERFACE(&d); d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 6; d.nbuttons = 4; d.nhats = 1; d.axis_mask = 0x3f; d.button_mask = 0x0f;
    a = SDL_AttachVirtualJoystick(&d);
    gp = SDL_OpenGamepad(a);
    printf("first  instance id = %u\n", (unsigned)a);
    SDL_DetachVirtualJoystick(a);
    b = SDL_AttachVirtualJoystick(&d);
    printf("second instance id = %u  %s\n", (unsigned)b, a == b ? "(reused)" : "(DIFFERENT)");
    SDL_UpdateJoysticks(); SDL_PumpEvents(); while (SDL_PollEvent(&e)) {}
    SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(b), 0, 20000);
    SDL_UpdateJoysticks(); SDL_PumpEvents();
    printf("new instance LEFTX = %d\n", (int)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX));
    printf("old handle still opens a live joystick? %s\n",
           SDL_GetJoystickFromID(a) ? "yes" : "no -- the handle is stale");
    return 0;
}
