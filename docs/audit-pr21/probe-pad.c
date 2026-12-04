/* What does SDLop announce for the fake Xbox 360 pad? */
#include <SDL3/SDL.h>
#include <stdio.h>

int main(void)
{
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) { printf("init failed: %s\n", SDL_GetError()); return 1; }
    int n = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    printf("joysticks: %d\n", n);
    for (int i = 0; i < n; ++i) {
        SDL_Joystick *j = SDL_OpenJoystick(ids[i]);
        if (!j) continue;
        printf("  [%u] %s  axes=%d buttons=%d hats=%d\n", (unsigned)ids[i], SDL_GetJoystickName(j),
               SDL_GetNumJoystickAxes(j), SDL_GetNumJoystickButtons(j), SDL_GetNumJoystickHats(j));
        SDL_Gamepad *gp = SDL_OpenGamepad(ids[i]);
        if (gp) {
            printf("      gamepad accelerometer: %s   gyro: %s\n",
                   SDL_GamepadHasSensor(gp, SDL_SENSOR_ACCEL) ? "YES" : "no",
                   SDL_GamepadHasSensor(gp, SDL_SENSOR_GYRO) ? "YES" : "no");
            printf("      RIGHTX present: %s   RIGHTY present: %s   LEFTX present: %s\n",
                   SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX) ? "yes" : "NO",
                   SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY) ? "yes" : "NO",
                   SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_LEFTX) ? "yes" : "NO");
            char *m = SDL_GetGamepadMapping(gp);
            printf("      mapping: %s\n", m ? m : "(null)");
            SDL_free(m);
            SDL_CloseGamepad(gp);
        }
        SDL_CloseJoystick(j);
    }
    SDL_free(ids);
    SDL_Quit();
    return 0;
}
