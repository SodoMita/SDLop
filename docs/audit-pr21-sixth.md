# PR #21 audit — round 6

Head audited: `611df52` ("gamepad: key the trigger transform on the control, not
the axis code").

## Verdict

**No new findings.** Round 5's finding is fixed properly, both of my round-5
items are addressed, and the areas I had not probed in six rounds — sensors
(#20) and force feedback (#18) — hold up under direct testing. That is a
different result from the previous five rounds, so the detail below is what I
actually ran rather than what I reviewed.

Two things I got wrong while writing this round are recorded at the end,
because both looked like regressions and neither was.

## Round 5, verified fixed

`sdloP_trigger_range_value()` now keys the evdev range transform on the gamepad
control being driven, and keeps the code check as a fallback gated on
`!identity_codes`. Consequences I checked:

- A stick on a fabricated `ABS_Z`/`ABS_RZ` index reports negative again
  (`r5/triggercode.c`: all ok).
- The two triggers agree with each other: with both sources equal, LEFT and
  RIGHT read the same.
- **The event path and the getter agree across the whole trigger range.** I
  swept the source range at four points with getter-vs-event comparison: 0
  mismatches. That is the invariant round 3 was about, now holding in a case
  (triggers) that previously was not covered at all.
- `~` on a button-driven trigger complements the range (rest = 32767, pressed =
  0) instead of producing `-32767`, which was outside what a trigger can report.
- The half-axis and the range transform no longer fight: a control that sets a
  half keeps source space, so `righttrigger:-a4` is representable.

Round 5's low finding is also addressed: the edge caches are now primed from
live state in `sdloP_apply_stored_mapping()`, so a control whose idle value is
not 0 is announced on its first move (verified: an inverted stick's first move
emits), and re-applying a mapping no longer describes the mapping's history.

## Sensors (#20) — no findings

Driven through a virtual pad with two announced sensors:

- `SDL_GamepadHasSensor` is true only for the announced types.
- Data rates are reported per sensor (250 Hz from the descriptor).
- **No sensor events before the sensor is enabled**, one per update after, none
  after disabling — the enable gate is real, not cosmetic.
- `SDL_GetGamepadSensorData` on a *disabled* sensor returns the last data and
  true. That looks wrong until you read SDL3: `SDL_GetGamepadSensorData`
  (`SDL_gamepad.c:3932-3954`) copies `sensor->data` unconditionally and does not
  consult the enabled flag either. Not a divergence.

## Force feedback (#18) — no findings

A virtual pad is the only FF device reachable here, and it exercises the same
transport indirection the real backends use (`desc.Rumble`/`desc.RumbleTriggers`
→ `device_rumble`/`device_trigger_rumble`):

- `SDL_RumbleGamepad` and `SDL_RumbleGamepadTriggers` reach the device with the
  arguments intact (`0x4000/0x8000`, `0x1234/0x5678`).
- Stopping (`0, 0, 0`) reaches the device with zeros, i.e. it is a real stop and
  not a no-op.
- A device callback that returns `false` makes `SDL_RumbleGamepad` return
  false — the failure is propagated rather than swallowed.
- A pad with no FF callbacks fails with "That operation is not supported" and
  sets an error.

Probes for this round are in `docs/audit-pr21/r6/`: `sensors.c`, `rumble.c`,
`triggerrange.c`, and `virtualtrigger.c` (kept because it is the probe that
showed me my premise was wrong — see below).

## What I could not verify

- **The evdev path is still unverified in this sandbox.**
  `test_gamepad_sensors` and `test_evdev_joystick` pass here only because they
  print `SKIP: /dev/uinput unavailable` and exit 0 — a green tick that asserts
  nothing. So the claim that real evdev devices are unaffected by the rewrite
  rests on the author's environment, not on anything reproduced here.
- **Hidraw.** No device.

The good news for that gap: the transform is now keyed on the control, and the
evdev fixture binds `leftx:a3`/`rightx:a0`/`righttrigger:a5` — identity positions,
which the new code handles either way. The one shape that would break the code
path is a *stick* bound to `ABS_Z`/`ABS_RZ` on a real device; the
`!identity_codes` fallback catches it, and that is the branch I cannot run.

## Verification

`611df52`, three clean builds:

| build | result |
| --- | --- |
| video-less RelWithDebInfo, `ctest` | 41/42 — only `test_web` |
| same + `-DSDLOP_SANITIZERS=ON`, `ctest -j1` | 41/42 — only `test_web` |
| all subsystems OFF (`SDL_JOYSTICK=OFF` …) | 41/42 — only `test_web` |

All seven probes (`r3/` ×4, `r4/` ×2, `r5/triggercode.c`) pass on this head;
the r3/r4 set passes from `0e27f8d` onward and `r5` from `611df52`.

## Two things I got wrong this round

Both are worth recording because each looked like a regression for a few
minutes and neither was:

1. **"Virtual triggers are double-transformed."** I assumed a virtual pad's axis
   values arrive in gamepad space, so `lefttrigger:a4` set to 32767 "should"
   read 32767. It reads 32767 today and read 24576 for a source of 16384 — which
   looked like the evdev halving applied twice. Then I read SDL3's own header:
   `SDL_SetJoystickVirtualAxis` says *"when sending trigger axes, you should
   scale the value to the full range of Sint16. For example, a trigger at rest
   would have the value of `SDL_JOYSTICK_AXIS_MIN`"* — centred, not 0..32767.
   The range transform is therefore correct for virtual pads too, and my probe
   was built on a wrong premise. The original code got this accidentally right
   (identity code 4 is not `ABS_Z`); the new code gets it right on purpose.

2. **"An evdev pad's stick-on-trigger-code goes negative into a clamped
   control."** Correct in principle, but `identity_codes` means the code *is*
   the index, so a stick at `righty:a2` needs code 2 == `ABS_Z` anyway. The
   `!identity_codes` fallback does exactly that and the probe now passes.

The lesson is the same one the author's own commit message draws: none of these
are decidable from the code alone, and the SDL3 header is the tie-breaker.
