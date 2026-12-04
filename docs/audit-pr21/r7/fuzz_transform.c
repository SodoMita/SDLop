/* Drive the transform/emit code with adversarial-but-accepted mappings and
 * random input, under ASan+UBSan. Every accepted mapping here is applied to a
 * real device, so this reaches sdloP_apply_stored_mapping, both emitters, the
 * getters, and the hat path with indices the grammar allows but no sane file
 * contains (a255, b255, h255.9, contradictory halves, ~ on everything). */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

static unsigned long long rng = 0x13198A2E03707344ULL;
static unsigned rnd(void) { rng = rng * 6364136223846793005ULL + 1442695040888963407ULL; return (unsigned)(rng >> 33); }

static const char *names[] = {
    "leftx", "lefty", "rightx", "righty", "lefttrigger", "righttrigger",
    "a", "b", "x", "y", "back", "start", "guide", "leftshoulder", "rightshoulder",
    "dpup", "dpdown", "dpleft", "dpright", "misc1", "touchpad",
};
static const char *values[] = {
    "a0", "a1", "a2", "a3", "a4", "a5", "a255", "a9",
    "b0", "b1", "b2", "b3", "b255", "b9",
    "h0.1", "h0.2", "h0.4", "h0.8", "h0.16", "h1.1", "h0.0",
    "+a0", "-a0", "+a4", "-a4", "+a255", "-a255",
    "a0~", "b0~", "a4~~", "+a0~", "-a0~", "h0.1~",
};

int main(void)
{
    SDL_VirtualJoystickDesc d;
    char mapping[1024];
    SDL_Event ev;
    int cycles = 0, applied = 0, neg_trig = 0, neg_shown = 0;

    if (!SDL_Init(SDL_INIT_GAMEPAD)) return 77;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 6; d.nbuttons = 11; d.nhats = 2;
    d.axis_mask = 0x3f; d.button_mask = 0x7ff;

    for (int i = 0; i < 12000; ++i) {
        SDL_JoystickID id;
        SDL_Gamepad *gp;
        char guid[64];

        /* learn the GUID */
        id = SDL_AttachVirtualJoystick(&d);
        if (!id) break;
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof(guid));
        SDL_DetachVirtualJoystick(id);

        /* a random mapping, kept only if the validator accepts it */
        {
            size_t off = (size_t)SDL_snprintf(mapping, sizeof(mapping), "%s,Fuzz Pad", guid);
            int fields = 1 + (int)(rnd() % 8);
            for (int f = 0; f < fields && off < sizeof(mapping) - 40; ++f) {
                off += (size_t)SDL_snprintf(mapping + off, sizeof(mapping) - off, ",%s:%s",
                                            names[rnd() % (sizeof(names)/sizeof(names[0]))],
                                            values[rnd() % (sizeof(values)/sizeof(values[0]))]);
            }
            if (SDL_AddGamepadMapping(mapping) < 0) {
                continue;
            }
            applied++;
        }

        id = SDL_AttachVirtualJoystick(&d);
        if (!id) continue;
        gp = SDL_OpenGamepad(id);
        if (!gp) { SDL_DetachVirtualJoystick(id); continue; }

        for (int step = 0; step < 12; ++step) {
            switch (rnd() % 3) {
            case 0:
                SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(id),
                                           (int)(rnd() % 6), (Sint16)(rnd() & 0xffff));
                break;
            case 1:
                SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(id),
                                             (int)(rnd() % 11), (rnd() & 1) != 0);
                break;
            default:
                SDL_SetJoystickVirtualHat(SDL_GetJoystickFromID(id),
                                          (int)(rnd() % 2), (Uint8)(rnd() % 16));
                break;
            }
            SDL_UpdateJoysticks();
            SDL_PumpEvents();
            /* touch every getter so the recompute path runs too */
            /* Invariant: a trigger reports 0..32767. A negative value means the
             * range transform was skipped or applied in the wrong order. */
            for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
                Sint16 v = SDL_GetGamepadAxis(gp, (SDL_GamepadAxis)a);
                if ((a == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || a == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) && v < 0) {
                    neg_trig++;
                    if (neg_shown < 3) {
                        neg_shown++;
                        printf("NEGATIVE TRIGGER: axis %d = %d with mapping %s\n", a, (int)v, mapping);
                    }
                }
            }
            for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
                (void)SDL_GetGamepadButton(gp, (SDL_GamepadButton)b);
                (void)SDL_GamepadHasButton(gp, (SDL_GamepadButton)b);
            }
            for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) (void)SDL_GamepadHasAxis(gp, (SDL_GamepadAxis)a);
            { char *mtext = SDL_GetGamepadMapping(gp); SDL_free(mtext); }
            while (SDL_PollEvent(&ev)) { }
            cycles++;
        }
        SDL_CloseGamepad(gp);
        SDL_DetachVirtualJoystick(id);
    }

    printf("fuzz3: %d mappings applied, %d input steps, %d negative trigger readings, no crash\n",
           applied, cycles, neg_trig);
    SDL_Quit();
    return 0;
}
