# PR #21 audit — round 7

Head audited: `b4a14a1` ("gamepad: drop the trigger-code fallback, and make skips
visible").

## Verdict

**No new findings that I can substantiate.** The commit fixes one real defect
that *I* introduced in round 5, fixes the invisible-skip problem I raised in
round 6, and survives the first fuzzing this audit has done. One loose end from
my own harness is recorded below as unresolved rather than as a finding.

## The round-5 fallback I suggested was wrong

I proposed gating the trigger range transform on `!identity_codes` as a fallback
for real evdev pads. `b4a14a1` removes it, and is right to:

> A control that IS a trigger is already caught by the control check whatever its
> source code is, so the fallback was reachable only for a NON-trigger control fed
> from a trigger axis — exactly the case that must not be transformed.

That is a clean argument and it is correct: the fallback's only reachable input
was a stick bound onto `ABS_Z`/`ABS_RZ`, which it then squashed into `0..32767` —
the round-5 defect again, on a device with genuine codes. I checked the shipped
code (`sdloP_trigger_range_value()` is now a two-line control check) and it is
what I should have proposed in the first place. His new `test_gamepad_sensors`
case covers it on the only fixture with real codes, and it cannot run here
(see below), so I verified the *reasoning* and the shape of the code, not the
case.

I also confirmed the rewrite is not a regression elsewhere: all eleven probes
from rounds 3–6 pass on this head (`r3/` ×4, `r4/` ×2, `r5/triggercode.c`,
`r6/` ×4).

## The skip problem is fixed

Round 6's complaint was that `test_gamepad_sensors` printed a green tick having
asserted nothing. It now returns 77 and CMake sets `SKIP_RETURN_CODE 77`; ctest
reports `***Skipped` for both it and `test_evdev_joystick` instead of `Passed`.

One caveat on the claim that "under sudo both genuinely Pass": **in this sandbox
they skip even as root**, because there is no `/dev/uinput` device to open at
all — `/dev/uinput` and `/dev/input` do not exist. So that half of the commit
message is unverified here. It does not matter for the fix, which is about the
unprivileged case, and that case now behaves.

I audited `main()`'s control flow for the obvious hazard of a skip flag masking
real failures: `skipped` is set only on the two paths that jump to `cleanup`
*before* any assertion runs, and every other exit path falls through to the
normal `failures == 0` report. No masking.

## Fuzzing (new this round)

Seven rounds in, the mapping parser had never been fuzzed. A
`gamecontrollerdb.txt` is untrusted input from the network, so the entry point
sees arbitrary bytes. Two probes, both under ASan+UBSan with
`detect_leaks=1`:

- **`r7/fuzz_parser.c`** — 300,000 inputs: mutations of four valid
  gamecontrollerdb-shaped lines, fully random bytes including embedded NULs, and
  long unseparated input. Result: 293,786 rejected, 8,214 accepted, **no crash,
  no leak, no UBSan diagnostic**. I then checked what the accepted mutations
  were: every one corrupted only the GUID hex or the device name, i.e. the
  free-text fields. No mutation that hit a binding passed the validator, which
  is the validator doing its job ("a typo is an error, not a silently dead
  control").
- **`r7/fuzz_transform.c`** — the other direction: 10,454 *accepted* mappings
  applied to live virtual devices with 125,448 random input steps, every getter
  and `Has*` call touched each step. Indices the grammar allows but no real file
  contains (`a255`, `b255`, `h255.9`, `h0.0`, contradictory halves, `~` on
  everything). Result: no crash, no leak, and **0 negative trigger readings** —
  the round-5 range guarantee holds under adversarial mappings, not just the
  ones the tests use.

That is the first evidence in this audit that the transform layer is robust to
input it was not designed around, rather than merely correct on the shapes I
thought to write.

## Unresolved: a getter/event disagreement I could not reproduce

`r7/agreement_sweep.c` sweeps random accepted mappings and checks the invariant
rounds 3–5 were about: the getter must agree with the last
`SDL_EVENT_GAMEPAD_AXIS_MOTION` until new input arrives. It reports roughly 400
disagreements in 16,000 comparisons, always the same shape — last event
`32767`, getter `0`, on a button-driven axis, with the harness's own dump
showing the button still held.

I could not substantiate any of them:

- Re-running the same case under an instrumented build shows the getter
  returning `32767` at that instant, via the button path, with the button set.
- Every minimal reproduction is self-consistent: one mapping, two sequential
  mappings (re-applied mid-hold), duplicate bindings on the same control.
- The obvious mechanical explanation — a stale gamepad handle after the
  harness's re-attach — is ruled out: instance ids are not reused after a
  detach (`r7/reinstance.c`: first attach id 1, second id 2), and the harness
  prints that the gamepad it queries is the instance it is driving.

So this is an open question about **my harness**, not a finding against the
tree, and it is recorded that way in the probe file. I am not counting it as a
round-7 finding and would not want it cited as one.

## Verification

| build | result |
| --- | --- |
| video-less RelWithDebInfo, `ctest` | 41/42, `test_web` failed, 2 evdev tests skipped |
| same + `-DSDLOP_SANITIZERS=ON`, `ctest -j1` | 41/42, same |

Both `test_gamepad_sensors` and `test_evdev_joystick` now report `Skipped` rather
than `Passed`, which is the fix working.

## Still not verified

The evdev path, for the seventh round running, and now explicitly rather than
implicitly: `/dev/uinput` does not exist in this sandbox and `sudo` does not
conjure one. Everything I have said about the evdev transform is inference from
the code and from upstream SDL3, never a measurement of a real evdev device.
`b4a14a1`'s new assertion lives entirely in that unverifiable region — which is
exactly why making the skip visible matters, and now does.
