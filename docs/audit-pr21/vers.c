/* The drop-in question: an app built against stock SDL3 initialises the desc the
 * documented way and passes sizeof(desc). Does SDLop accept it? */
#include <SDL3/SDL.h>
#include <stdio.h>
int main(void)
{
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);

    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);           /* exactly what the SDL3 docs say */
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 4; d.nbuttons = 8;
    d.axis_mask = 0x0f; d.button_mask = 0xff;

    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    printf("desc.version = sizeof(desc) = %u\n", (unsigned)d.version);
    printf("SDL_AttachVirtualJoystick -> %u  (%s)\n", (unsigned)id, id ? "accepted" : SDL_GetError());
    if (id) SDL_DetachVirtualJoystick(id);
    SDL_Quit();
    return id ? 0 : 1;
}
