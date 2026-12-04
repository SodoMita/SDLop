/* Needs /dev/uinput (run under sudo). Proves that a mapping the app stores is
 * ignored for the controls that make a pad usable as a gamepad. */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/uinput.h>
#include <string.h>

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); failures++; } else printf("ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

int main(void)
{
    int fd = open("/dev/uinput", O_RDWR);
    if (fd < 0) { printf("SKIP: no /dev/uinput\n"); return 0; }
    ioctl(fd, UI_SET_EVBIT, EV_ABS); ioctl(fd, UI_SET_EVBIT, EV_KEY);
    short axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY };
    for (unsigned i = 0; i < 4; ++i) ioctl(fd, UI_SET_ABSBIT, axes[i]);
    short keys[] = { BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_START, BTN_SELECT };
    for (unsigned i = 0; i < 8; ++i) ioctl(fd, UI_SET_KEYBIT, keys[i]);
    struct uinput_user_dev uidev; memset(&uidev, 0, sizeof(uidev));
    snprintf(uidev.name, sizeof(uidev.name), "SDLop Inert Mapping Pad");
    uidev.id.bustype = BUS_USB; uidev.id.vendor = 0x1234; uidev.id.product = 0x5678;
    for (unsigned i = 0; i < 4; ++i) { uidev.absmin[axes[i]] = -32768; uidev.absmax[axes[i]] = 32767; }
    write(fd, &uidev, sizeof(uidev));
    ioctl(fd, UI_DEV_CREATE);
    usleep(200000);

    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
    sleep(1);

    int n = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    SDL_JoystickID id = 0;
    for (int i = 0; i < n; ++i) {
        const char *nm = SDL_GetJoystickNameForID(ids[i]);
        if (nm && strstr(nm, "Inert")) id = ids[i];
    }
    CHECK(id != 0, "device found");
    if (!id) return 1;

    char guid[64];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof(guid));
    char m[512];
    /* Same physical layout as the built-in table, but written out in full: this
     * is what any gamecontrollerdb line for this pad looks like. */
    snprintf(m, sizeof(m),
             "%s,Inert Pad,leftx:a0,lefty:a1,rightx:a2,righty:a3,"
             "lefttrigger:b6,righttrigger:b7,a:b0,b:b1,x:b2,y:b3,"
             "start:b4,back:b5,leftshoulder:b6,rightshoulder:b7", guid);
    CHECK(SDL_AddGamepadMapping(m) == 1, "mapping accepted");

    SDL_Gamepad *gp = SDL_OpenGamepad(id);
    CHECK(gp != NULL, "opens as gamepad");
    if (gp) {
        CHECK(SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_LEFTX), "LEFTX bound");
        CHECK(SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX), "RIGHTX bound");
        CHECK(SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_SOUTH), "SOUTH bound");
        char *inforce = SDL_GetGamepadMapping(gp);
        printf("reported mapping: %.90s...\n", inforce ? inforce : "(null)");
        SDL_free(inforce);
        SDL_CloseGamepad(gp);
    }
    SDL_free(ids);
    SDL_Quit();
    ioctl(fd, UI_DEV_DESTROY); close(fd);
    printf(failures ? "FAILED %d\n" : "all ok\n", failures);
    return failures != 0;
}
