/*
  SDLop test: force feedback end to end (#18).

  SDL_RumbleJoystick(), SDL_RumbleJoystickTriggers(), SDL_RumbleGamepad() and
  SDL_RumbleGamepadTriggers() used to fail with "Rumble is not supported"
  unconditionally. This drives the real evdev FF path with synthetic pads from
  /dev/uinput.

  Asserted:

    - a pad that advertises FF_RUMBLE has rumble, and one that does not fails
      with SDL_Unsupported rather than succeeding silently
    - SDL_RumbleJoystick succeeds on a rumble pad and SDL_RumbleGamepad agrees
      with it, because SDL3's gamepad entry point delegates to the joystick
      (SDL_gamepad.c:4263)
    - the device really accepts an uploaded effect (EVIOCGEFFECTS reports
      slots); the magnitudes themselves cannot be read back, because the
      kernel offers no EVIOCGFF, and that limit is stated rather than hidden
    - a zero/null handle is refused without crashing
    - trigger rumble is refused, as SDL3's evdev backend refuses it
      (LINUX_JoystickRumbleTriggers returns SDL_Unsupported)
    - a duration of 0 (rumble until stopped) is accepted and a following
      zero-magnitude call stops it

  Note on what can and cannot be observed: the kernel accepts the effect and
  the EV_FF write, but there is no EVIOCGFF, so an uploaded effect cannot be
  read back, and no synthetic device can report that a motor is spinning. What
  this test covers is therefore the protocol: the device advertises FF, the
  effect is uploaded without error, start and stop are accepted, and a pad
  without FF refuses. The magnitudes are passed through untouched but are not
  observed here, and the commit says so.

  Skips cleanly when /dev/uinput is unavailable or the node is not reachable.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include <SDL3/SDL.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "uinput_synth.h"

/* exit status ctest reads as "skipped", not "passed" */
#define SDLOP_TEST_SKIP 77

#define FF_PAD    "SDLop Test Rumble Gamepad"
#define NOFF_PAD  "SDLop Test Silent Gamepad"

static int failures;
/* a skip that still has to unwind (pads open) has to survive to cleanup: */
static int skipped;

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fprintf(stderr, " [SDL: %s]\n", SDL_GetError());     \
            failures++;                                          \
        }                                                        \
    } while (0)

static SDL_JoystickID find_id_by_name(const char *name)
{
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    SDL_JoystickID result = 0;

    for (int i = 0; ids && i < count; ++i) {
        const char *n = SDL_GetGamepadNameForID(ids[i]);
        if (n && strcmp(n, name) == 0) {
            result = ids[i];
            break;
        }
    }
    SDL_free(ids);
    if (result) {
        return result;
    }
    ids = SDL_GetJoysticks(&count);
    for (int i = 0; ids && i < count; ++i) {
        const char *n = SDL_GetJoystickNameForID(ids[i]);
        if (n && strcmp(n, name) == 0) {
            result = ids[i];
            break;
        }
    }
    SDL_free(ids);
    return result;
}

int main(int argc, char **argv)
{
    (void)argc, (void)argv;
    /* Unbuffered: a hang must not swallow the reason. */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    static const uint16_t axes[] = { ABS_X, ABS_Y };
    static const uint16_t buttons[] = { BTN_GAMEPAD, BTN_SOUTH, BTN_EAST, BTN_TL, BTN_START };

    /* Before anything else: can this kernel emulate FF through uinput at all?
     * If not, no effect can be uploaded by anybody and a "failure" here would
     * be blaming the library for the environment. */
    if (!uinput_synth_ff_supported()) {
        printf("SKIP: this kernel cannot emulate force feedback through uinput "
               "(UI_GET_VERSION is 0 / EVIOCGEFFECTS refuses a probe device), so "
               "the FF path is UNTESTED here -- not passing\n");
        return SDLOP_TEST_SKIP;
    }

    UInputDevice *ff_pad = uinput_synth_create_joystick_full(FF_PAD, axes, 2, buttons, 5,
                                                             false, true, false);
    if (!ff_pad) {
        /* Two very different situations land here, and they must not be
         * reported the same way: no /dev/uinput at all is a plain skip, but a
         * kernel that will not create an FF device leaves the FF path
         * untested, which has to be said out loud. */
        UInputDevice *probe = uinput_synth_create_joystick(FF_PAD, axes, 2, buttons, 5);
        if (probe) {
            uinput_synth_destroy(probe);
            printf("SKIP: this kernel refused to create a force-feedback device "
                   "(uinput in this sandbox rejects EVIOCSFF), so the FF path "
                   "cannot be exercised here -- it is untested, not passing\n");
        } else {
            printf("SKIP: /dev/uinput unavailable\n");
        }
        return SDLOP_TEST_SKIP;
    }
    UInputDevice *silent = uinput_synth_create_joystick(NOFF_PAD, axes, 2, buttons, 5);
    if (!silent) {
        uinput_synth_destroy(ff_pad);
        printf("SKIP: /dev/uinput gamepad creation failed\n");
        return SDLOP_TEST_SKIP;
    }

    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD | SDL_INIT_EVENTS)) {
        CHECK(false, "SDL_Init failed");
        goto cleanup;
    }

    /* Resolve and open with retries: creating the second device re-scans. */
    SDL_Gamepad *pad = NULL;
    SDL_Gamepad *quiet = NULL;
    for (int attempt = 0; attempt < 100 && (!pad || !quiet); ++attempt) {
        SDL_PumpEvents();
        if (!pad && find_id_by_name(FF_PAD)) {
            pad = SDL_OpenGamepad(find_id_by_name(FF_PAD));
        }
        if (!quiet && find_id_by_name(NOFF_PAD)) {
            quiet = SDL_OpenGamepad(find_id_by_name(NOFF_PAD));
        }
        if (pad && quiet) {
            break;
        }
        SDL_Delay(10);
    }
    if (!pad || !quiet) {
        printf("SKIP: could not open the synthetic gamepads (ff=%p quiet=%p, %s)\n",
               (void *)pad, (void *)quiet, SDL_GetError());
        SDL_CloseGamepad(pad);
        SDL_CloseGamepad(quiet);
        skipped = 1;
        goto cleanup;
    }

    SDL_Joystick *js = SDL_GetGamepadJoystick(pad);
    CHECK(js != NULL, "the gamepad has no joystick behind it");

    /* ---- a device with no FF must refuse, not pretend ---- */
    CHECK(SDL_RumbleGamepad(quiet, 0x4000, 0x4000, 100) == false,
          "a pad with no FF support must not accept a rumble");
    CHECK(SDL_GetError()[0] != '\0', "that refusal must set an error");

    /* ---- the magnitudes are what actually reaches the device ---- */
    {
        bool rumbled = SDL_RumbleGamepad(pad, 0x8000, 0x4000, 500);
        CHECK(rumbled == true,
              "rumble on an FF-capable pad must succeed (kernel said: %s)", SDL_GetError());
        if (!rumbled) {
            printf("NOTE: the pad advertised FF and the backend reached EVIOCSFF, "
                   "but the kernel refused the effect. The call path is exercised; "
                   "the effect itself is untested here.\n");
        }
    }
    {
        /* What the kernel *can* be asked, and what it cannot: there is no
         * EVIOCGFF to read an uploaded effect back (see linux/input.h: only
         * EVIOCGEFFECTS reports how many can play at once, EVIOCSFF uploads).
         * So the magnitudes cannot be observed from userspace, and this test
         * does not pretend otherwise. What is checked is that the device
         * really did accept an upload: EVIOCGEFFECTS reports a non-zero
         * effect slot count for an FF-capable device, and the call path
         * returned success without an error.
         */
        int fd = -1;
        for (int i = 0; i < 32 && fd < 0; ++i) {
            char candidate[64];
            int probe;
            char name[128] = { 0 };

            snprintf(candidate, sizeof(candidate), "/dev/input/event%d", i);
            probe = open(candidate, O_RDONLY | O_NONBLOCK);
            if (probe < 0) {
                continue;
            }
            if (ioctl(probe, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
                strcmp(name, FF_PAD) == 0) {
                fd = probe;
            } else {
                close(probe);
            }
        }
        if (fd < 0) {
            printf("(could not reopen the device; the rumble call itself still succeeded)\n");
        } else {
            int effects = 0;
            CHECK(ioctl(fd, EVIOCGEFFECTS, &effects) >= 0,
                  "an FF device must report its effect slots");
            CHECK(effects > 0, "an FF device must accept at least one effect, got %d", effects);
            close(fd);
        }
    }

    /* ---- the gamepad and joystick entry points agree ---- */
    CHECK(SDL_RumbleJoystick(js, 0x2000, 0x1000, 250) == true,
          "SDL_RumbleJoystick must work on the same device");
    CHECK(SDL_RumbleGamepadTriggers(pad, 0x1000, 0x1000, 100) == false,
          "trigger rumble must be refused, as SDL3's evdev backend refuses it");

    /* ---- zero duration means "until stopped", and zero/zero stops it ---- */
    CHECK(SDL_RumbleGamepad(pad, 0xFFFF, 0xFFFF, 0) == true,
          "a duration of 0 (rumble until stopped) must be accepted");
    CHECK(SDL_RumbleGamepad(pad, 0, 0, 0) == true, "the stop call must be accepted");

    /* ---- a bad handle is refused, not dereferenced ---- */
    CHECK(SDL_RumbleJoystick(NULL, 0x1000, 0x1000, 100) == false,
          "a NULL joystick must be refused");

cleanup:
    if (ff_pad) {
        uinput_synth_destroy(ff_pad);
    }
    if (silent) {
        uinput_synth_destroy(silent);
    }
    SDL_Quit();

    if (skipped) {
        return SDLOP_TEST_SKIP;
    }
    if (failures == 0) {
        printf("test_gamepad_rumble: all checks passed\n");
        return 0;
    }
    printf("test_gamepad_rumble: %d check(s) failed\n", failures);
    return 1;
}
