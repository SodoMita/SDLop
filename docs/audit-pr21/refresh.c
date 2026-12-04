/* §3: a mapping for an unrelated GUID must not disturb a virtual joystick.
 * Needs no privileges. Build against the PR head:
 *   cc -o refresh refresh.c -I<repo>/include <build>/libsdlop.a -lm -lpthread -ldl
 * On 99bc72e the LEFTX/HasAxis state is what to watch across
 * SDL_AddGamepadMapping(); SDLOP_RefreshGamepadMappings() re-runs setup on
 * every gamepad and sdloP_setup_gamepad() resets both tables to 0xff, which is
 * where a virtual device's mask-derived table comes from. */
#include <SDL3/SDL.h>
#include <stdio.h>

int main(void)
{
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) { printf("init: %s\n", SDL_GetError()); return 1; }

    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.version = 2;                 /* see vers.c: the documented value is rejected */
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 2;                   /* fewer than the six a gamepad can have */
    d.nbuttons = 4;
    d.axis_mask = 0x03;            /* LEFTX, LEFTY only */
    d.button_mask = 0x0f;          /* SOUTH, EAST, WEST, NORTH only */

    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    if (!id) { printf("attach: %s\n", SDL_GetError()); return 1; }
    SDL_Gamepad *gp = SDL_OpenGamepad(id);
    if (!gp) { printf("open: %s\n", SDL_GetError()); return 1; }

    printf("before: LEFTX=%d RIGHTX=%d SOUTH=%d GUIDE=%d\n",
           SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_LEFTX),
           SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX),
           SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_SOUTH),
           SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_GUIDE));

    SDL_AddGamepadMapping("341a0000000000000000000000000000,Some Other Pad,leftx:a0,a:b0");

    printf("after:  LEFTX=%d RIGHTX=%d SOUTH=%d GUIDE=%d\n",
           SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_LEFTX),
           SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX),
           SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_SOUTH),
           SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_GUIDE));
    printf("an unrelated mapping changed the line above: a virtual pad's mask\n"
           "should still be what it reports.\n");

    SDL_CloseGamepad(gp);
    SDL_DetachVirtualJoystick(id);
    SDL_Quit();
    return 0;
}
