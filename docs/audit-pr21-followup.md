# Audit, follow-up: PR #21 at `99bc72e`

Second pass, after the author answered the first review with commit
`99bc72e` ("address PR #21 review"). Reviewed `5559a3d..99bc72e`, rebuilt
three ways, ran the suite (plain, all-off, ASan+UBSan), and re-checked each
claim against SDL 3.4.20 and the kernel sources.

**Verdict: much better, and still not ready.** Five of the six findings are
genuinely fixed and the sixth is honestly re-scoped. But the new commit adds
two things the first review could not see: virtual joysticks are now broken for
every app that initialises the description the documented way, and the mapping
"wiring" applies only to controls that were not already bound — which is
exactly the opposite of what a mapping is for. §2 below is the one to decide
before merging.

---

## What was fixed, and is now right

| First-review finding | State at `99bc72e` |
| --- | --- |
| §1 xpad right stick eaten as gyro | **Fixed.** Rule is now `has_rxyz && accel_prop`; a new fixture reproduces xpad's exact axis set and asserts six axes, `RIGHTX`/`RIGHTY`/`RIGHT_TRIGGER` present and no sensors. |
| §3 accelerometer scale | **Fixed.** 8192 counts/g and 1024 counts/deg/s, and the test now asserts 1 g in → `SDL_STANDARD_GRAVITY` out plus a 4 g full-scale check. |
| §4 all-off suite | **Fixed, and more than reported.** The configure itself was failing (`WL_GEN_DIR` unset while the Wayland-server test block only required `WAYLAND_SERVER_FOUND`); that block now also requires `SDL_WAYLAND`. `test_fbdev`/`test_fbdev_device` follow `SDL_FBDEV`, `test_dropin_compat` asserts the refusal under `SDL_HAPTIC_DISABLED`. I reproduced both configurations: **98%, only the pre-existing `test_web`**, in the video-less build and in the all-off build. |
| §6 sensor index/alloc | **Fixed.** `SDLOP_JoystickAddSensor()` returns the sensor it created and both callers copy through it. |
| §5 hidraw surface | **Re-scoped in place** rather than trimmed, with the looseness recorded at the point a reader hits it, and the 3 s `opendir` rescan replaced by an inotify watch on `/sys/class/hidraw` with the timed scan as fallback. Acceptable. |
| use-after-free in the old test | **Caught and removed** by the author — the "a closed gamepad must not report sensors" check read a freed handle. Confirmed: handle validation reads a magic field. |
| §2 mapping stored but never consulted | **Partially.** See below. |

Also correct, and checked against `drivers/hid/hid-playstation.c`: `DS_ACC_RES_PER_G`
is 8192 and `DS_ACC_RANGE` is 4×8192, so the author is right that my suggested
`2g / 32768` normalisation would have read a resting pad as 2 g. The *values*
in the fix are right.

## 1. High: virtual joysticks reject the documented initialisation

`src/SDL_joystick.c:1166` and `:1196`:

```c
#define SDLOP_VIRTUAL_JOYSTICK_DESC_VERSION 2
...
if (desc->version == 0 || desc->version > SDLOP_VIRTUAL_JOYSTICK_DESC_VERSION) {
    return SDL_SetError("Unsupported virtual joystick description version %" SDL_PRIu32, ...), 0;
}
```

`SDL_INIT_INTERFACE()` — the initialisation the header's own doc comment names,
and the only one upstream accepts — sets `version` to **`sizeof(desc)`**, which
is 136 on this header. SDL3's check is `desc->version < sizeof(*desc)`
(`src/joystick/virtual/SDL_virtualjoystick.c:145`), i.e. "must be at least as
large as the struct we know", with a comment saying older versions are to be
added there. A version of 2 is not a version any SDL3 app produces.

Measured (`docs/audit-pr21/vers.c`):

```
desc.version = sizeof(desc) = 136
SDL_AttachVirtualJoystick -> 0  (Unsupported virtual joystick description version 136)
```

So every SDL3 application that attaches a virtual joystick fails on SDLop, and
`tests/test_virtual_joystick.c` cannot see it because it sets `desc.version = 2`
by hand in five places (`:241`, `:523`, `:552`, `:577`, `:598`). The existing
"unknown description version must be rejected" check uses 99, so it passes for
the wrong reason.

This is a drop-in break in a function the repository's own header documents as
taking `SDL_INIT_INTERFACE()`, and it silently disables the whole feature.
Fix: compare against `sizeof(SDL_VirtualJoystickDesc)` the way SDL does, and
have the test use `SDL_INIT_INTERFACE()` instead of a literal.

Note the sentence at `:1163` ("SDL_virtualjoystick.h holds it as
`SDL_VIRTUAL_JOYSTICK_DESC_VERSION`") is wrong in upstream as well — that macro
does not exist at `f00dc919`, and `SDL_INIT_INTERFACE` sets the size. The
comment currently justifies the value from a header that says something else.

## 2. High: the mapping is applied only where it changes nothing

`sdloP_apply_stored_mapping()` (`src/SDL_joystick.c:277-315`) runs *after* the
built-in `ABS_*` table and deliberately leaves a control alone when the mapping
does not name it — fine. But every branch that *does* matter is a `continue`:

```c
} else if (kind == SDLOP_GP_SOURCE_BUTTON && index >= 0 && index < j->num_buttons) {
    /* A button standing in for an axis ... nothing to set here beyond leaving
     * the built-in entry alone. */
    continue;
}
...
} else if (kind == SDLOP_GP_SOURCE_HAT && index >= 0 && index < j->num_hats) {
    /* dpad directions come from a hat; ... which is already the default. Keep it. */
    continue;
}
```

and nothing anywhere consumes `b->inverted` or `b->hat_mask` (grep: the only
mentions outside the parser are the clears and the lookup copy-out). In
practice the applier changes exactly two things: an axis-to-axis rebind, and a
button-to-button rebind. Everything that makes a gamecontrollerdb line worth
loading — triggers on axes, a `h0.1`-bound d-pad, `guide`, `misc1`, a
half-axis, a button mapped to an axis — is stored, reported, and ignored.

The author's own hedges in the reply are what make this visible: "Half-axes and
hats-driving-axes are parsed and recorded but not applied". Those two are not
edge cases; they are most of the reason the DB exists. The new test only proves
the axis-to-axis case (`leftx:a3,rightx:a0`), which is the one path that works.

Two consequences worth separating:

* **The claim is still ahead of the code.** `SDL_GetGamepadMapping()` now
  returns the stored text (`:1899-1912`), so an app is told the mapping in force
  is one that is not in force. Reporting the built-in table while the app's text
  sits unused was wrong; reporting the app's text while the built-in table is
  what runs is a different wrong. The honest options are to apply the bindings
  fully, to report `SDL_GetGamepadMapping()` from the tables actually used, or
  to refuse mappings whose bindings cannot be applied — not to store and claim.
* **A full mapping string is inert for a pad the built-in table already
  knows.** The bundled-testable case is the reported one: a pad whose built-in
  `ABS_*` table exists gets the same controls, in the same place, whether or not
  the app loaded its mapping. Only a rebind that disagrees with the built-in
  table has an effect, and the built-in table's reading of a standard pad is
  usually right, so the visible delta for a normal app is near zero.

`docs/audit-pr21/inert.c` is the reproducer: declare a pad on uinput, add a
complete mapping for its own GUID, then ask `SDL_GamepadHasAxis()` /
`SDL_GamepadHasButton()`. It needs `/dev/uinput`, which this container does not
have (the module is not in the kernel, so a `mknod` does not help), so the
finding is read off the source; the author can run it as root where the suite's
devices work.

## 3. Medium: an unrelated mapping can perturb a virtual joystick

`SDLOP_RefreshGamepadMappings()` re-runs `sdloP_setup_gamepad()` on **every**
connected gamepad whenever the table changes, and `sdloP_setup_gamepad()`
starts by resetting both tables to `0xff`. For a virtual joystick the
`axis_mask`/`button_mask` mapping installed at attach time
(`SDL_AttachVirtualJoystick`, `:1300-1310`) lives only in those tables, so a
refresh discards it, and nothing re-derives it: `sdloP_setup_gamepad()` has no
virtual branch and a virtual device has no evdev codes to map.

Measured (`docs/audit-pr21/refresh.c`, no privileges needed). A virtual pad
declaring `naxes = 2, nbuttons = 4, axis_mask = 0x03, button_mask = 0x0f`, then
one `SDL_AddGamepadMapping()` for an unrelated GUID:

```
before: LEFTX=1 RIGHTX=0 SOUTH=1 GUIDE=0
after:  LEFTX=1 RIGHTX=0 SOUTH=0 GUIDE=0
```

`SOUTH` goes from true to false because its table entry was reset and the
virtual device's mask is never re-applied (`SDL_GamepadHasAxis/HasButton` are
direct `gpad_*[x] != 0xff` reads, `:2215-2219` and the button equivalent).
Loading `gamecontrollerdb.txt` at startup does exactly this to every virtual
device in the process. The refresh should skip virtual devices, or
`sdloP_setup_gamepad()` should rebuild the mask-derived table for them.

## 4. Medium: the accelerometer comment argues from a wrong premise

The new values are right, and the justification under them is not:

```
 * ... hid-playstation creates the sensor node with
 * input_set_abs_params(sensors, ABS_X, -DS_ACC_RANGE, DS_ACC_RANGE, 16, 0),
 * and the 5th and 6th arguments are fuzz and flat, not resolution -- the
 * absinfo.resolution that EVIOCGABS returns is left at 0.
```

`hid-playstation.c` sets it on the next three lines:

```c
input_set_abs_params(sensors, ABS_X, -accel_range, accel_range, 16, 0);
input_abs_set_res(sensors, ABS_X, accel_res);     /* DS_ACC_RES_PER_G = 8192 */
```

So on a real DualShock/DualSense sensor node `absinfo.resolution` is **8192**,
not 0, and the fallback is not what a real pad uses. The conclusion ("the
defaults are 8192/1024") is still correct, but a future reader who checks the
argument will find it false and may "fix" the default back. Say instead that
the real node reports the resolution and the default matches it because a node
advertising the PS range almost always does — which is also a testable claim:
set `resolution` on the uinput fixture and assert the value does not change.

## 5. Low

* `SDLOP_RefreshGamepadMappings()` is called with no joysticks initialised (an
  app can add a mapping before `SDL_Init`); it goes through `SDL_LockJoysticks()`
  unconditionally. Check whether that lock is safe before init, or guard on
  `SDL_WasInit(SDL_INIT_JOYSTICK)`.
* `sdlop_gp_parse_bindings()` has no bound check before `(Uint8)SDL_atoi(...)`:
  `leftx:a300` wraps to 44 and then silently does not apply. Harmless today, but
  a mapping with a typo'd index is now a mapping that quietly maps nothing.
* The `SDLOP_GP_SOURCE_NONE` comment in `sdlop_joystick_internal.h` sits above
  the wrong declaration (`SDLOP_RefreshGamepadMappings`), so the kind constants
  read as if they belong to it.

## Verification

| | |
| --- | --- |
| `cmake`/`ninja`, video-less | clean (4 warnings, pre-existing style) |
| `ctest -j2`, video-less | 41/41 registered minus `test_web` → **only `test_web` fails** |
| `ctest -j2`, all subsystems off | **only `test_web` fails**; configure is clean now |
| `ctest -j1` under ASan+UBSan (Debug) | same single failure, no sanitizer reports |
| `docs/audit-pr21/vers.c` | **fails**: `Unsupported virtual joystick description version 136` |
| `docs/audit-pr21/refresh.c` | **fails**: `SOUTH` 1 → 0 after an unrelated mapping |
| `docs/audit-pr21/inert.c` | not run — no `/dev/uinput` in this container (kernel module absent; a `mknod` does not create it) |
| SDL 3.4.20 `SDL_virtualjoystick.c:145`, `SDL_hidapi_ps4/5.c`, `hid-playstation.c` | §1, §4 confirmed |

## Order of work

1. §1 — one comparison, and it currently disables a whole documented API. Also
   switch the test to `SDL_INIT_INTERFACE()` so it cannot regress again.
2. §2 — choose: apply the bindings, or stop claiming them. Do not ship the
   `SDL_GetGamepadMapping()` change on its own.
3. §3 — the refresh is a new regression risk for virtual devices; skip them.
4. §4 — correct the comment before someone trusts it.
