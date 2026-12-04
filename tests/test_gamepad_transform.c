/*
  SDLop test: the value transforms a stored mapping can ask for (SDL_joystick.c).

  The mapping database test (test_gamepad_mapping.c) covers the grammar and the
  priority rules; the sensors test covers the transforms end to end through
  uinput, which needs /dev/uinput. This test needs neither: it attaches a
  virtual gamepad, stores a mapping for its GUID, and asserts the four things a
  mapping can ask of a value that the 1:1 table cannot express --

    - an inverted axis ("leftx:a0~") reports the negated value
    - a half-axis pair ("leftx:+a0" and "lefty:-a0") splits one source axis
      between two gamepad controls, each of which only sees its own half
    - a button driving an axis ("lefttrigger:b2") deflects it while held
    - an axis driving a button ("a:a1") presses it past the centre
    - a hat bit driving a button ("dpup:h0.4") presses it, and wins over the
      built-in dpad table

  Note on half-axes: a negative half ("-aN") is asserted to report the
  magnitude of the negative side (so -20000 reads +20000, a trigger-shaped
  0..32767 value) and to agree between the event path and the getter. SDL3
  itself does not negate: it rescales the input range to the output range, so a
  negative half on a trigger surfaces the raw negative value. Either rule is
  defensible; having the event and the getter disagree is not, and that was the
  state of the tree when this test was written.

  Every one of those is checked twice: as an *event* and through the getter.
  The distinction matters. Each of these paths had a version where the getter
  answered correctly and no event was ever delivered (and one where repeated
  events were delivered), so a test that only polls
  SDL_GetGamepadButton()/SDL_GetGamepadAxis() passes over a dead event path.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/
#include <SDL3/SDL.h>

#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, ...)                                          \
    do {                                                          \
        if (!(cond)) {                                            \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);  \
            fprintf(stderr, __VA_ARGS__);                         \
            fprintf(stderr, " [SDL: %s]\n", SDL_GetError());      \
            failures++;                                           \
        }                                                         \
    } while (0)

/* One virtual gamepad, re-attached per case so each case starts from the state
 * a program would see on a fresh device. */
typedef struct Fixture
{
    SDL_VirtualJoystickDesc desc;
    char guid[64];
    SDL_JoystickID id;
    SDL_Gamepad *gp;
} Fixture;

/* The mapping has to exist before the device attaches: attaching applies the
 * stored mapping for the GUID, and nothing re-applies it afterwards. So the
 * GUID is learned from a throwaway attach first. */
static void fixture_learn_guid(Fixture *f, int naxes, int nbuttons, int nhats)
{
    SDL_JoystickID probe;

    SDL_INIT_INTERFACE(&f->desc);
    f->desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    f->desc.naxes = naxes;
    f->desc.nbuttons = nbuttons;
    f->desc.nhats = nhats;
    f->desc.axis_mask = (naxes >= 6) ? 0x3f : (Uint32)((1u << naxes) - 1u);
    f->desc.button_mask = (Uint32)((1ull << nbuttons) - 1ull);

    probe = SDL_AttachVirtualJoystick(&f->desc);
    CHECK(probe != 0, "attaching the probe device failed");
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(probe), f->guid, sizeof(f->guid));
    SDL_DetachVirtualJoystick(probe);
}

static void fixture_open(Fixture *f, const char *bindings)
{
    char mapping[1024];
    int rc;
    SDL_Event ev;

    SDL_snprintf(mapping, sizeof(mapping), "%s,Transform Pad,%s", f->guid, bindings);
    rc = SDL_AddGamepadMapping(mapping);
    /* 1 = added, 0 = updated; either is success, -1 is not. */
    CHECK(rc >= 0, "mapping \"%s\" rejected: %s", bindings, SDL_GetError());

    f->id = SDL_AttachVirtualJoystick(&f->desc);
    CHECK(f->id != 0, "attaching the device failed");
    f->gp = SDL_OpenGamepad(f->id);
    CHECK(f->gp != NULL, "SDL_OpenGamepad failed");

    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    while (SDL_PollEvent(&ev)) {
        /* drain the ADDED traffic */
    }
}

static void fixture_close(Fixture *f)
{
    if (f->gp) {
        SDL_CloseGamepad(f->gp);
        f->gp = NULL;
    }
    if (f->id) {
        SDL_DetachVirtualJoystick(f->id);
        f->id = 0;
    }
}

/* Push one axis/hat and return the gamepad events it produced. */
static void push_axis(Fixture *f, int axis, Sint16 value)
{
    SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(f->id), axis, value);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
}

static void push_button(Fixture *f, int button, bool down)
{
    SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(f->id), button, down);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
}

/* Count the motions for one axis, draining the queue: call it ONCE per push,
 * with the axis you care about, or use count_two_axis_events(). */
static int count_axis_events(int gaxis, Sint16 *last)
{
    SDL_Event ev;
    int n = 0;

    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && ev.gaxis.axis == gaxis) {
            n++;
            if (last) {
                *last = ev.gaxis.value;
            }
        }
    }
    return n;
}

/* One drain, two axes: a mapping can turn one source into two gamepad axes, so
 * the two have to be counted from the same pass over the queue. */
static void count_two_axis_events(int a1, Sint16 *v1, int *n1,
                                  int a2, Sint16 *v2, int *n2)
{
    SDL_Event ev;

    *n1 = 0;
    *n2 = 0;
    while (SDL_PollEvent(&ev)) {
        if (ev.type != SDL_EVENT_GAMEPAD_AXIS_MOTION) {
            continue;
        }
        if (ev.gaxis.axis == a1) {
            (*n1)++;
            *v1 = ev.gaxis.value;
        } else if (ev.gaxis.axis == a2) {
            (*n2)++;
            *v2 = ev.gaxis.value;
        }
    }
}

static int count_button_events(int gbutton, bool down)
{
    SDL_Event ev;
    int n = 0;

    while (SDL_PollEvent(&ev)) {
        if ((ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
             ev.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
            ev.gbutton.button == gbutton && ev.gbutton.down == down) {
            n++;
        }
    }
    return n;
}

/* ---- "leftx:a0~": the value is negated ---- */
static void test_inverted_axis(void)
{
    Fixture f;
    Sint16 got = 0;
    int n;

    memset(&f, 0, sizeof(f));
    fixture_learn_guid(&f, 2, 2, 0);
    fixture_open(&f, "leftx:a0~,lefty:a1");

    push_axis(&f, 0, 20000);
    n = count_axis_events(SDL_GAMEPAD_AXIS_LEFTX, &got);
    CHECK(n == 1, "leftx:a0~ must emit exactly one motion (got %d)", n);
    CHECK(got == -20000, "leftx:a0~ must negate +20000 (event said %d)", (int)got);
    CHECK(SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFTX) == -20000,
          "leftx:a0~ getter must agree (got %d)",
          (int)SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFTX));

    fixture_close(&f);
}

/* ---- "leftx:+a0" and "lefty:-a0": one source, two controls, one half each ---- */
static void test_half_axes(void)
{
    Fixture f;
    Sint16 lx = 0, ly = 0;
    int nx, ny;

    memset(&f, 0, sizeof(f));
    fixture_learn_guid(&f, 2, 2, 0);
    fixture_open(&f, "leftx:+a0,lefty:-a0");

    /* Negative source: LEFTX clamps to 0, LEFTY takes the half as positive. */
    push_axis(&f, 0, -20000);
    count_two_axis_events(SDL_GAMEPAD_AXIS_LEFTX, &lx, &nx, SDL_GAMEPAD_AXIS_LEFTY, &ly, &ny);
    CHECK(nx == 1 && lx == 0, "leftx:+a0 with -20000 must report 0 (got %d events, value %d)", nx, (int)lx);
    CHECK(ny == 1 && ly == 20000, "lefty:-a0 with -20000 must report +20000 (got %d events, value %d)", ny, (int)ly);
    CHECK(SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFTX) == 0,
          "leftx:+a0 getter must agree (got %d)",
          (int)SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFTX));
    /* The assertion that matters is that the two paths agree about the same
     * instant; whether a negative half reads positive or negative is a
     * contract decision (see the note in this file), not a bug either way.
     * What was a bug: the event said +20000 and the getter said -20000. */
    CHECK(SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFTY) == ly,
          "lefty:-a0 getter must agree with the event: event %d, getter %d",
          (int)ly, (int)SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFTY));
    CHECK(SDL_abs((int)ly) == 20000,
          "lefty:-a0 must report the full magnitude of -20000 (got %d)", (int)ly);

    /* Positive source: the other way round. */
    push_axis(&f, 0, 20000);
    count_two_axis_events(SDL_GAMEPAD_AXIS_LEFTX, &lx, &nx, SDL_GAMEPAD_AXIS_LEFTY, &ly, &ny);
    CHECK(nx == 1 && lx == 20000, "leftx:+a0 with +20000 must report 20000 (got %d events, value %d)", nx, (int)lx);
    CHECK(ny == 1 && ly == 0, "lefty:-a0 with +20000 must report 0 (got %d events, value %d)", ny, (int)ly);
    CHECK(SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFTY) == 0,
          "lefty:-a0 getter must agree the negative half is idle (got %d)",
          (int)SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFTY));

    fixture_close(&f);
}

/* ---- "lefttrigger:b2": a button deflects an axis while held ---- */
static void test_button_drives_axis(void)
{
    Fixture f;
    Sint16 got = 0;
    int n;

    memset(&f, 0, sizeof(f));
    fixture_learn_guid(&f, 2, 4, 0);
    fixture_open(&f, "leftx:a0,lefty:a1,lefttrigger:b2");

    CHECK(SDL_GamepadHasAxis(f.gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER),
          "an axis driven by a button must report as present");

    push_button(&f, 2, true);
    n = count_axis_events(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, &got);
    CHECK(n == 1, "pressing b2 must emit exactly one LEFTRIGGER motion (got %d)", n);
    CHECK(got == SDL_MAX_SINT16, "b2 held must deflect LEFTRIGGER fully (got %d)", (int)got);
    CHECK(SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) == SDL_MAX_SINT16,
          "getter must agree (got %d)",
          (int)SDL_GetGamepadAxis(f.gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));

    /* The button path runs whenever any button moves, so an unrelated button
     * must not re-deliver the deflection. */
    push_button(&f, 0, true);
    n = count_axis_events(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, &got);
    CHECK(n == 0, "an unrelated button press must not re-emit LEFTRIGGER (got %d)", n);
    push_axis(&f, 0, 1234);
    n = count_axis_events(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, &got);
    CHECK(n == 0, "an unrelated axis move must not re-emit LEFTRIGGER (got %d)", n);

    push_button(&f, 2, false);
    n = count_axis_events(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, &got);
    CHECK(n == 1 && got == 0, "releasing b2 must return the axis to 0 once (got %d events, value %d)", n, (int)got);

    fixture_close(&f);
}

/* ---- "a:a1": an axis presses a button past the centre ---- */
static void test_axis_drives_button(void)
{
    Fixture f;
    int n;

    memset(&f, 0, sizeof(f));
    fixture_learn_guid(&f, 2, 2, 0);
    fixture_open(&f, "leftx:a0,lefty:a1,a:a1");

    CHECK(SDL_GamepadHasButton(f.gp, SDL_GAMEPAD_BUTTON_SOUTH),
          "a button driven by an axis must report as present");

    push_axis(&f, 1, 20000);
    n = count_button_events(SDL_GAMEPAD_BUTTON_SOUTH, true);
    CHECK(n == 1, "crossing above centre must emit exactly one SOUTH down (got %d)", n);
    CHECK(SDL_GetGamepadButton(f.gp, SDL_GAMEPAD_BUTTON_SOUTH),
          "getter must agree SOUTH is held");

    /* Still positive: not a new edge. */
    push_axis(&f, 1, 30000);
    n = count_button_events(SDL_GAMEPAD_BUTTON_SOUTH, true);
    CHECK(n == 0, "a further positive move must not repeat SOUTH down (got %d)", n);

    push_axis(&f, 1, 0);
    n = count_button_events(SDL_GAMEPAD_BUTTON_SOUTH, false);
    CHECK(n == 1, "returning to centre must emit exactly one SOUTH up (got %d)", n);
    CHECK(!SDL_GetGamepadButton(f.gp, SDL_GAMEPAD_BUTTON_SOUTH),
          "getter must agree SOUTH is released");

    push_axis(&f, 1, -20000);
    n = count_button_events(SDL_GAMEPAD_BUTTON_SOUTH, false);
    CHECK(n == 0, "a negative move is not a press (got %d)", n);

    fixture_close(&f);
}

/* ---- "dpup:h0.4": a hat bit presses a button, and beats the built-in table ---- */
static void test_hat_drives_button(void)
{
    Fixture f;
    int n;

    memset(&f, 0, sizeof(f));
    fixture_learn_guid(&f, 2, 4, 1);
    /* SDL_HAT_DOWN is 4. The built-in table maps hat UP to DPAD_UP, so a
     * DPAD_UP press on hat DOWN can only come from this mapping. */
    fixture_open(&f, "leftx:a0,lefty:a1,a:b0,dpup:h0.4");

    CHECK(SDL_GamepadHasButton(f.gp, SDL_GAMEPAD_BUTTON_DPAD_UP), "DPAD_UP is present");

    SDL_SetJoystickVirtualHat(SDL_GetJoystickFromID(f.id), 0, SDL_HAT_DOWN);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    n = count_button_events(SDL_GAMEPAD_BUTTON_DPAD_UP, true);
    CHECK(n == 1, "hat DOWN with dpup:h0.4 must emit exactly one DPAD_UP down (got %d)", n);
    CHECK(SDL_GetGamepadButton(f.gp, SDL_GAMEPAD_BUTTON_DPAD_UP),
          "getter must agree DPAD_UP is held");

    SDL_SetJoystickVirtualHat(SDL_GetJoystickFromID(f.id), 0, SDL_HAT_UP);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    n = count_button_events(SDL_GAMEPAD_BUTTON_DPAD_UP, true);
    CHECK(n == 0, "hat UP must not press DPAD_UP when the mapping says h0.4 (got %d)", n);
    CHECK(!SDL_GetGamepadButton(f.gp, SDL_GAMEPAD_BUTTON_DPAD_UP),
          "getter must agree DPAD_UP is released");

    fixture_close(&f);

    /* And a mapping that agrees with the built-in table must not deliver the
     * press twice: the built-in dpad path has to yield to it. */
    fixture_open(&f, "leftx:a0,lefty:a1,a:b0,dpup:h0.1");
    SDL_SetJoystickVirtualHat(SDL_GetJoystickFromID(f.id), 0, SDL_HAT_UP);
    SDL_UpdateJoysticks();
    SDL_PumpEvents();
    n = count_button_events(SDL_GAMEPAD_BUTTON_DPAD_UP, true);
    CHECK(n == 1, "dpup:h0.1 must emit DPAD_UP exactly once, not twice (got %d)", n);

    fixture_close(&f);
}

int main(void)
{
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 77; /* skip: no virtual joystick support in this build */
    }

    test_inverted_axis();
    test_half_axes();
    test_button_drives_axis();
    test_axis_drives_button();
    test_hat_drives_button();

    SDL_Quit();

    if (failures == 0) {
        printf("test_gamepad_transform: all checks passed\n");
        return 0;
    }
    printf("test_gamepad_transform: %d check(s) failed\n", failures);
    return 1;
}
