# Audit, third pass: PR #21 at `3b86287`

Reviewed `99bc72e..3b86287` (two commits: `e880cbb` for the §7/§8 notes,
`3b86287` for the second review). Rebuilt three ways, ran the suite, re-ran the
three reproducers from the previous pass, and wrote four more against the new
mapping-transform code.

**Verdict: the four findings from the previous pass are fixed and I verified
each one. One thing is still not true — half-axes — and the new transform code
has two defects of its own.** Nothing here is a regression against `main`; this
is the last mile on a feature that is now mostly correct.

---

## Verified fixed

| Previous finding | Evidence at `3b86287` |
| --- | --- |
| §1 virtual desc version | `docs/audit-pr21/vers.c` now prints `-> 1 (accepted)`; the check is `desc->version < sizeof(*desc)`, and the test uses `SDL_INIT_INTERFACE()` in all five places. |
| §3 unrelated mapping perturbed virtual pads | `docs/audit-pr21/refresh.c` now prints `SOUTH=1` before and after; `SDLOP_RefreshGamepadMappings()` skips `virtual_device` and returns early when the subsystem is down. |
| §2 mapping applied only where it changed nothing | Inversion, button→axis, axis→button and button→button all move values now; `-a0~` inverts in both the event and the getter. |
| §4 accelerometer comment | Rewritten, and made testable with a uinput fixture that sets `absinfo.resolution` to 8192 and asserts the same 1 g as the default path. Good correction. |
| §5 low: `a300`, struct ordering, refresh-before-init | All three done. The index bound is now a parse error and is verified by mutation. |
| `SDL_SendJoystickVirtualSensorData()` stub (noted two passes ago) | Implemented, with the same gating as the other virtual setters. |

Suite: video-less **only `test_web`**, all-off **only `test_web`**, ASan+UBSan
`-j1` **only `test_web`**. Same three configurations as the previous pass.

One useful thing fell out of this round on my side: the previous pass's
`refresh.c` carried a `desc.version = 2` workaround, and after the version fix
that made it fail at attach. A reproducer that encodes a bug can hide the next
one — worth remembering for anything we both keep.

## 1. High: half-axes are still inert — claimed twice now

The reply says "axis→axis with `~` inversion **and half-axis clamping**". There
is no code behind the half-axis half of that sentence:

* `sdlop_gp_parse_bindings()` never sets `b->half` (grep: `\.half` and `half =`
  do not appear in `SDL_gamepad_mapping.c`; the informational comment at `:428`
  still says half-axes are "recorded and ignored").
* `sdloP_apply_stored_mapping()` therefore only ever writes `gpad_axis_src[a].half = 0`.
* The clamp in `SDLOP_JoystickSendAxis()` (`half == 1 && out < 0 → 0`, and the
  mirror for 2) can never fire, and `sdloP_gamepad_axis_from_joystick()` takes a
  `clamp_half` parameter it immediately discards with `(void)clamp_half`.

Measured (`docs/audit-pr21/r3/halfaxis.c`, no privileges) with
`leftx:+a0,lefty:-a0`:

```
ABS_X = -20000 -> LEFTX=-20000 (expect 0)  LEFTY=0 (expect 20000)
ABS_X = +20000 -> LEFTX=20000            LEFTY=0 (expect 0)
```

`lefty:-a0` is not just unclamped, it never receives the axis at all.

This matters more than the other three below because a split half-axis line is
how gamecontrollerdb expresses a combined trigger axis — the very case that was
supposed to be fixed. The author's own note on the previous commit ("recorded
and ignored rather than misread") is the honest state; the newer comment and the
review reply are not.

## 2. Medium: an axis-bound button never emits events

`SDLOP_JoystickSendAxis()` does not emit a `GAMEPAD_BUTTON_*` event for a button
whose source is an axis; only `SDLOP_JoystickSendButton()` does, and it returns
early for those entries (`if (... source != SDLOP_GP_SOURCE_BUTTON) continue;`).
An axis→button binding therefore changes `SDL_GetGamepadButton()` and the `Has`
answer, but an application that drives its input from the event queue — the
normal way — never sees the press.

Measured (`r3/hatbutton.c`, and the same shape for an axis): a mapping of
`dpup:h0.2` leaves `SDL_GetGamepadButton(DPAD_UP)` correct but the event stream
shows the *built-in* dpad (`hat-up → DPAD_UP down`), not the mapped direction.
The new `test_gamepad_sensors.c` case for `a:a1` asserts only
`SDL_GetGamepadButton()` after a `SDL_PumpEvents()`, so it passes while the
event path is untouched.

This is the same failure mode as the original §2 — a control that answers
queries and stays silent — moved from the getters to the events.

## 3. Medium: axis motion duplicates every button-driven axis event

`sdloP_update_axis_from_buttons()` is called from both `SendButton()` and
`SendAxis()`, and it pushes unconditionally — the comment says "an unchanged
push is harmless: SDL filters duplicates for axis events the same way", which is
not true of this tree's event queue.

Measured (`r3/dupaxis.c`): with `lefttrigger:b2`, one press of an *unrelated*
button emits a LEFTRIGGER motion (1), and three unrelated axis movements emit
three more:

```
FAIL: pressing an unrelated button must not emit LEFTRIGGER motion (got 1)
FAIL: moving an unrelated axis must not emit LEFTRIGGER motion (got 3)
```

Every axis event on the device now drags a spurious event for each
button-driven axis. It should be edge-triggered: keep the last pushed value per
gamepad axis and only push on change, the way `SendAxis`/`SendButton` already
do for their own paths.

## 4. Low

* `gpad_axis_src[].half` is reused for the *button index* when the source is a
  button, and `gpad_button_src[].invert` is reused for the *axis index* (or a
  packed `hat << 4 | mask`). It works, but the field named `invert` holding an
  axis index is how the next defect gets written. A union or three named fields
  would cost nothing.
* `sdlop_gp_binding_index()` returns -1 on overflow and the callers cast the
  result straight to `Uint8`, so an unusable index becomes 255 rather than a
  rejection. The validator already rejects `a300`, so this is only reachable if
  the two ever disagree — but the cast is the wrong default.
* `sdlop_gp_valid_value()`'s h-branch re-scans the digits it already validated
  to bound them. Correct, just duplicated logic that can drift from the a/b
  branch.

## Verification

| Configuration | Result |
| --- | --- |
| video-less, `ctest -j2` | only `test_web` (pre-existing) |
| all subsystems off, `ctest -j2` | only `test_web`; configure clean |
| Debug + ASan/UBSan, `ctest -j1` | only `test_web`; no sanitizer reports |
| `vers.c` | passes (was failing) |
| `refresh.c` | passes (was failing; reproducer itself corrected) |
| `inert.c` | not run — no `/dev/uinput` in this container |
| `r3/halfaxis.c` | **fails 2** — §1 |
| `r3/transforms.c`, `r3/hatbutton.c` | **fails** — §2 (and confirms inversion/button→axis work) |
| `r3/dupaxis.c` | **fails 2** — §3 |

## Order of work

1. §1 — either implement `+`/`-` (parser records the half, getter clamps) or
   restore the honest sentence and stop claiming it in the review summary.
   Given the reply already asserts it works, implementing is the smaller change.
2. §2 — emit the button event from the axis path, edge-triggered on `> 0`.
3. §3 — edge-trigger the button→axis push.
4. §4 — field naming before the next hand touches this code.
