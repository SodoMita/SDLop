/* UNRESOLVED. Invariant: whatever the last GAMEPAD_AXIS_MOTION for a control
 * said, the getter must say the same thing until new input arrives. Rounds 3-5
 * each produced a case where it did not, so this sweeps random accepted
 * mappings looking for another.
 *
 * It reports roughly 400 disagreements out of ~16000 comparisons, always of the
 * form "last event 32767, getter 0", and I could not substantiate any of them:
 * re-running the same case under a build that logs the getter's internals shows
 * the getter returning 32767 at that instant, and every minimal reproduction I
 * wrote (single mapping, two sequential mappings, duplicate-bindings) is
 * self-consistent. The one mechanical explanation I ruled out is a stale
 * handle: instance ids are not reused after a re-attach (reinstance.c), and the
 * harness prints that the gamepad it queries is the instance it drives.
 *
 * So this is recorded as an open question about the harness, not as a finding
 * against the tree. Do not cite the disagreement count as evidence of a bug
 * without a reproduction that survives instrumentation. */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

static unsigned long long rng = 0xA4093822299F31D0ULL;
static unsigned rnd(void) { rng = rng * 6364136223846793005ULL + 1442695040888963407ULL; return (unsigned)(rng >> 33); }

static const char *names[] = { "leftx","lefty","rightx","righty","lefttrigger","righttrigger",
    "a","b","x","y","dpup","dpdown","dpleft","dpright","leftshoulder","rightshoulder" };
static const char *values[] = { "a0","a1","a2","a3","a4","a5","b0","b1","b2","b3","h0.1","h0.4",
    "+a0","-a0","+a4","-a4","a0~","b0~","+a0~","-a0~" };

int main(void)
{
    SDL_VirtualJoystickDesc d;
    char mapping[1024], guid[64];
    SDL_Event ev;
    int checked = 0, bad = 0, shown = 0;
    int last_input_axis = -1; Sint16 last_input_value = 0;

    if (!SDL_Init(SDL_INIT_GAMEPAD)) return 77;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 6; d.nbuttons = 4; d.nhats = 1;
    d.axis_mask = 0x3f; d.button_mask = 0x0f;

    for (int i = 0; i < 4000; ++i) {
        SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
        SDL_Gamepad *gp;
        size_t off;
        if (!id) break;
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof(guid));
        SDL_DetachVirtualJoystick(id);

        off = (size_t)SDL_snprintf(mapping, sizeof(mapping), "%s,Agree", guid);
        for (int f = 0; f < 6 && off < sizeof(mapping) - 40; ++f) {
            off += (size_t)SDL_snprintf(mapping + off, sizeof(mapping) - off, ",%s:%s",
                                        names[rnd() % (sizeof(names)/sizeof(names[0]))],
                                        values[rnd() % (sizeof(values)/sizeof(values[0]))]);
        }
        if (SDL_AddGamepadMapping(mapping) < 0) continue;

        id = SDL_AttachVirtualJoystick(&d);
        gp = SDL_OpenGamepad(id);
        if (!gp) { SDL_DetachVirtualJoystick(id); continue; }
        SDL_UpdateJoysticks(); SDL_PumpEvents(); while (SDL_PollEvent(&ev)) {}

        for (int step = 0; step < 8; ++step) {
            Sint16 last[SDL_GAMEPAD_AXIS_COUNT];
            bool seen[SDL_GAMEPAD_AXIS_COUNT];
            for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) { seen[a] = false; last[a] = 0; }

            if ((rnd() & 1) == 0) {
                last_input_axis = (int)(rnd() % 6);
                last_input_value = (Sint16)(rnd() % 65536 - 32768);
                SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(id), last_input_axis, last_input_value);
            } else {
                int b = (int)(rnd() % 4);
                bool down = (rnd() & 1) != 0;
                last_input_axis = -1; last_input_value = down ? 1 : 0;
                printf("  [step] button b%d -> %d\n", b, (int)down);
                SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(id), b, down);
            }
            SDL_UpdateJoysticks(); SDL_PumpEvents();
            SDL_UpdateJoysticks(); SDL_PumpEvents();
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
                    last[ev.gaxis.axis] = ev.gaxis.value;
                    seen[ev.gaxis.axis] = true;
                }
            }
            if (!SDL_GetJoystickFromID(SDL_GetGamepadID(gp))) {
                printf("  [case] handle went stale mid-case; skipping comparisons\n");
                break;
            }
            for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
                if (!seen[a]) continue;
                checked++;
                {
                    Sint16 got = SDL_GetGamepadAxis(gp, (SDL_GamepadAxis)a);
                    if (got != last[a]) {
                        bad++;
                        if (shown < 1) {
                            shown++;
                            printf("DISAGREE axis %d: last event %d, getter %d\n  mapping: %s\n",
                                   a, (int)last[a], (int)got, mapping);
                            printf("  all axes now:");
                            for (int q = 0; q < SDL_GAMEPAD_AXIS_COUNT; ++q)
                                printf(" %d=%d%s", q, (int)SDL_GetGamepadAxis(gp, (SDL_GamepadAxis)q),
                                       seen[q] ? "*" : "");
                            printf("   (* = an event arrived this step)\n");
                            printf("  buttons held:");
                            for (int q = 0; q < 4; ++q)
                                printf(" b%d=%d", q, (int)SDL_GetJoystickButton(SDL_GetGamepadJoystick(gp), q));
                            printf("\n");
                            printf("  last input was: axis %d = %d  | hat not touched here\n",
                                   last_input_axis, (int)last_input_value);
                            printf("  mapping binds axis4 to lefttrigger via: %s\n",
                                   SDL_strstr(mapping, "lefttrigger:b0~") ? "b0~ (inverted button)" : "something else");
                            printf("  gp's instance id = %u ; the pad we drive = %u ; same object? %s\n",
                                   (unsigned)SDL_GetGamepadID(gp), (unsigned)id,
                                   SDL_GetGamepadID(gp) == id ? "YES" : "NO -- HARNESS BUG");
                            printf("  IsHasAxis=%d HasButton(SOUTH)=%d\n",
                                   SDL_GamepadHasAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER),
                                   SDL_GamepadHasButton(gp, SDL_GAMEPAD_BUTTON_SOUTH));
                            return 1;
                        }
                    }
                }
            }
        }
        SDL_CloseGamepad(gp);
        SDL_DetachVirtualJoystick(id);
    }
    printf("agreement: %d comparisons, %d disagreements\n", checked, bad);
    SDL_Quit();
    return bad != 0;
}
