# PR #21 audit — round 4

Head audited: `c03b283` ("gamepad: make the masks a default, and implement
half-axes"), pushed at 12:22Z, after round 3.

This round is different from the first three. Round 3 ended with three findings
and no fix; this round I wrote the fix, so the findings could be checked the way
the author checks his own — by making them fail. While I was doing that the
author pushed `c03b283`, which independently fixes two of the three latent
problems I had found and most of the half-axis path. Everything below is
therefore measured against `c03b283`, not against `3b86287`.

The patch is in this directory and is **not** on the author's branch. It is a
suggestion attached to the audit.

| file | what it is |
| --- | --- |
| `pr21-transform-fix.patch` | `git format-patch` output, applies to `c03b283` |
| `pr21-transform-fix.diff` | the same change as a plain diff |
| `r4/axisbutton.c` | probe: an axis-bound button must emit, once per edge |
| `r4/hatbutton.c` | probe: a hat-bound button must emit, and beat the built-in dpad table |
| (in the patch) `tests/test_gamepad_transform.c` | the durable version, as a ctest case |

## What `c03b283` fixed, and what it did not

Credit where it is due: `c03b283` closes round 3's finding 1 (half-axes) in the
event path, and it found **two defects I reported but had not identified as
separate** — `gpad_axis_src[].half` doubling as a button index, and
`SDL_AttachVirtualJoystick()` overwriting the applied mapping from `axis_mask`.
Both are real, both were in my round-3 §4 note as "overloaded fields" without
me seeing that they were the reason the half-axis pair could not work, and his
fix for both is the same shape as mine. His commit message also notes that the
existing `test_virtual_joystick` fixture used `b0` and all-ones masks, where the
aliasing and the mask bug are both invisible — that is a good catch and it is
the same lesson as round 3's "the test asserted the getter".

What is still open on `c03b283`, measured with the probes in this directory:

| probe | on `3b86287` | on `c03b283` | on `c03b283` + patch |
| --- | --- | --- | --- |
| `r3/transforms.c` | pass | pass | pass |
| `r3/halfaxis.c` | 1 fail | 1 fail | pass |
| `r3/dupaxis.c` | 2 fail | 2 fail | pass |
| `r3/hatbutton.c` | 2 fail | 2 fail | pass |
| `r4/axisbutton.c` | 2 fail | 2 fail | pass |
| `r4/hatbutton.c` | 3 fail | 3 fail | pass |
| `tests/test_gamepad_transform.c` | 13 fail | 9 fail | pass |

## The four findings on `c03b283`

### 1. Axis-bound buttons still emit nothing (medium)

`SDLOP_JoystickSendAxis()` walks only the axis table. `SDLOP_JoystickSendButton()`
skips every entry that is not a plain button, with this comment:

```c
continue; /* from an axis or a hat; those paths send it */
```

Neither path sends it. With `a:a1`, moving axis 1 positive changes
`SDL_GetGamepadButton()` and produces no event at all. The patch adds one
edge-triggered helper and calls it from both paths.

### 2. Hat-bound buttons still emit nothing, and are shadowed (medium)

Same gap, plus a second problem the round-3 probe did not separate out. The
built-in dpad loop in `SDLOP_JoystickSendHat()` runs before any mapping is
consulted, so with `dpup:h0.4` a hat DOWN press produces nothing while a hat UP
press produces `DPAD_UP` anyway — the built-in table answering for a direction
the mapping had claimed.

Round 3's probe was wrong about this in a way worth recording: it used
`dpup:h0.2` and called 2 "DOWN". In the mapping grammar the direction is a
`SDL_HAT_*` bit — `h0.1` up, `h0.2` right, `h0.4` down, `h0.8` left — so it
pressed RIGHT. `r3/hatbutton.c` is corrected in this branch; the finding stands
under the corrected fixture.

### 3. Duplicated axis events (medium)

`sdloP_update_axis_from_buttons()` still pushes unconditionally, on the stated
assumption that "SDL filters duplicates for axis events the same way". It does
not: one unrelated button press yields one spurious `LEFTTRIGGER` motion, and
three unrelated axis moves yield three more. The patch compares against the last
delivered value.

### 4. The getter and the event path disagree about a negative half (low)

With `lefty:-a0` and a source of `-20000`, on `c03b283`:

```
event:  LEFTY = +20000
getter: LEFTY = -20000
```

Both paths implement the half rule and they disagree. The event path negates a
negative half so it reads positive (trigger-shaped); the new `clamp_half` code
in the getter stops one step short and returns the raw value.

This one is worth flagging beyond the test, because `c03b283`'s own new test
codifies the disagreement. `tests/test_virtual_joystick.c:848` asserts

```c
CHECK(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) == -20000,
      "the negative half must follow the axis, got %d", ...);
```

while the event for the same input says `+20000`. So the tree now contains a
test that pins the getter-only side of the bug. The patch changes the getter to
match the event path, which inverts that one check; the one-line change is in
the patch's commit message.

## On what a half-axis *should* report

I looked at SDL3 3.4.20 rather than deciding this by taste. Its parser records a
half as an input range (`src/joystick/SDL_gamepad.c:1737-1746`: `'+'` →
`[0, AXIS_MAX]`, `'-'` → `[0, AXIS_MIN]`) and `SDL_PrivateGamepadGetAxis`
rescales from input range to output range (`SDL_gamepad.c:283-285`).

So SDL3 does **not** negate: for a trigger bound to a negative half it surfaces
the raw negative number, and for a stick bound to `+aN` it rescales to
`0..32767` rather than passing `-20000` through as `-20000`. The clamp in this
tree and the rescale here are therefore both approximations of a range transform
that the tree does not have. That is a design question for the PR, not a defect
I can call — so the patch does not change the rule, it makes the two paths apply
the same one, and the test asserts *agreement* plus *full magnitude* rather
than pinning a sign. It is the disagreement, not the sign convention, that is
the bug.

## Verification of the patch

Built `0ec0cb3` (`c03b283` + patch) from a clean tree, three configurations:

| build | result |
| --- | --- |
| video-less RelWithDebInfo, `ctest` | 41/42 — `test_web` (pre-existing) and `test_virtual_joystick` |
| same + `-DSDLOP_SANITIZERS=ON`, `ctest -j1` | 41/42, same two |
| all subsystems OFF (`SDL_JOYSTICK=OFF` …), `ctest` | 41/42, same two |

`test_virtual_joystick` is the one check described in finding 4; it is inverted
by making the two paths agree. Every probe in the table above also passes when
linked against the ASan+UBSan library with `detect_leaks=1`.

Two things I got wrong in this round, for the record: I first claimed a fourth
defect — that a bare `leftx:a0` was read as a negative half — and it is false
(the clamp only runs when a sign was present; verified directly). And the first
version of my own test asserted a *sign* for the negative half rather than
agreement, which is how I noticed the tree's test does the same thing.

## What I did not touch

The smaller items from round 3 §4 — `sdlop_gp_binding_index()` returning `-1`
into a `Uint8` cast, the redundant re-scan in the `h` branch of
`sdlop_gp_valid_value()` — are still there and still harmless for any mapping
the grammar accepts. They are not in this patch: mixing them in would make a
diff that fixes four user-visible behaviours harder to review than the defects
warrant.
