# PR #21 audit — round 5

Head audited: `0e27f8d` ("gamepad: close the remaining transform/fault gaps in
the event path").

## Summary

Round 4's four findings are **fixed, and fixed correctly**. `0e27f8d` takes the
patch from `docs/audit-pr21/r4/` and is byte-identical to it apart from the
one-line correction to `tests/test_virtual_joystick.c` that the patch's own
commit message asked for. All six probes pass unmodified; the suite is green in
all three configurations.

The author's verification claims also hold. I rebuilt independently rather than
reading his numbers:

| claim | verified |
| --- | --- |
| rel 105/106, san 105/106, alloff 43/44, only `test_web` | yes — 41/42 in each of the three builds here |
| `test_gamepad_transform` fails 9 checks without the source fix | yes (measured on `c03b283`) |
| the six probes pass against the ASan+UBSan library | yes |

So this round is not about those findings. It is about the one thing the PR's
own coverage is arranged not to see.

## Finding 1 (high): the evdev trigger transform fires on non-trigger axes, so a virtual pad's right stick cannot report negative — and the two triggers disagree

`sdloP_gamepad_axis_value()` (`src/SDL_joystick.c:544-556`) decides "this axis is
an evdev trigger" from the *fabricated* code table:

```c
Uint16 code = axis >= 0 && axis < joystick->num_axes ? joystick->axis_codes[axis] : 0;
if (code == ABS_Z || code == ABS_RZ) {
    return (Sint16)((value + 32768) / 2);
}
```

For a real evdev device that is right: the kernel supplies the code. But two
transports set `desc.identity_codes`, so "axis N" is given code N —
`SDL_AttachVirtualJoystick()` (`src/SDL_joystick.c:1532`) and the hidraw
transport (`src/SDL_joystick_hidraw.c:602`). `ABS_Z` is 2 and `ABS_RZ` is 5, and
on a six-axis pad those are the indices the **right stick** occupies.

Two consequences, both reproduced by `r5/triggercode.c`:

```
FAIL: rightx:a2 must report +20000, got 26384
FAIL: rightx:a2 must report -20000 (a stick has a negative side), got 6384
FAIL: with both trigger sources at rest the two triggers must agree, got LEFT=0 RIGHT=16384
FAIL: the same source value on both triggers must read the same, got LEFT=16384 RIGHT=24576
```

1. **A stick axis at index 2 or 5 is squashed from -32768..32767 to 0..32767.**
   It cannot report negative at all: source `-30000` reads `1384`. On a virtual
   pad rightx/righty are exactly those indices.
2. **The two triggers disagree with each other.** Of the six axes only index 5
   happens to be `ABS_RZ`, so with both trigger sources at the same value:
   `LEFT_TRIGGER=0` and `RIGHT_TRIGGER=16384`.

Severity is high because the second one is silent and asymmetric: a virtual
pad's right trigger rests at half-pressed and left does not, which is exactly the
kind of thing a game reads as "the user is holding the trigger".

**This is not introduced by the PR.** I checked `3b86287` and the same four
checks fail, and `git log -S ABS_RZ` puts the transform in `8e1e310`, on `main`.
What the PR does is make it unobservable: this PR is the one that builds its
entire transform test suite (`tests/test_gamepad_transform.c`,
`test_virtual_joystick.c`'s transform sections) on **virtual** pads, the one
transport where the heuristic misfires. The evdev fixture in
`tests/test_gamepad_sensors.c` is the only place where these values are checked
against real codes, and it skips without `/dev/uinput` — in this sandbox and in
any CI without it.

The fix is one line of intent, not a rewrite: the transform should depend on what
the *control* is, not on what the source axis's code happens to be — i.e. only
apply the `0..32767` mapping when the gamepad axis being driven is
`LEFT_TRIGGER`/`RIGHT_TRIGGER`, or when the device is a real evdev device.
Whoever owns that decision should decide, rather than the fabricated table.

(For completeness: a trigger bound to `b2~` reads `-32767`, the same clamp order
issue as round 3 — the code negates the digital value instead of producing the
inverted *range*. With finding 1 this is the whole of what remains in the
transform layer.)

## Finding 2 (low): the new edge state predates the "does the mapping still say this" question

Both edge checks are keyed on state that survives a re-apply rather than on the
mapping:

- `gpad_button_edge[]` (`src/SDL_joystick.c:630`) is only cleared in
  `sdloP_apply_stored_mapping()`, and `SDLOP_RefreshGamepadMappings()` skips
  virtual devices (`:2215`, for a documented reason), so on a virtual pad it
  never clears. Removing the binding that produced a press therefore leaves a
  press that no subsequent input can release.
- `gpad_axis_src[].last_from_button` (`:670`) is zeroed by the same reset, so
  "reset while a button-driven axis is deflected" becomes a trailing `0` motion
  rather than the axis's current value.

I could not turn either into a wrong reading through the public API on this head:
`SDL_SetGamepadMapping()` only ever touches the GUID the instance already has, and
re-applying an identical mapping resets to the same state (checked directly, not
inferred). It is worth noting because the edge state is now a cache that has
to be kept true by whoever edits the tables, and there are two such writers.

## What I could not verify

- **Hidraw.** Whether finding 1 bites on a real DualSense over this transport
  depends on whether its stick axes really land on indices 2/5 with
  `identity_codes` set. No hidraw device here.
- **evdev.** `tests/test_gamepad_sensors.c` and the uinput fixtures still cannot
  run: this sandbox has no `/dev/uinput` or `/dev/input`. Everything above is on
  virtual pads, which is the transport whose codes are fabricated — so finding 1
  is squarely inside what I *can* reproduce, and the evdev side is what I cannot.

## Verification of this round

`0e27f8d`, three configurations, all built from a clean worktree:

| build | result |
| --- | --- |
| video-less RelWithDebInfo, `ctest` | 41/42 — only `test_web` |
| same + `-DSDLOP_SANITIZERS=ON`, `ctest -j1` | 41/42 — only `test_web` |
| all subsystems OFF (`SDL_JOYSTICK=OFF` …) | 41/42 — only `test_web` |

Six round-3/round-4 probes: pass on all heads from `0e27f8d` (and fail on
`c03b283` as previously reported). `r5/triggercode.c`: 4 failures on `0e27f8d`
and on `3b86287`, in the ASan+UBSan build too.
