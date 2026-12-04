# Audit: PR #21 — gamepad mapping DB, sensors, force feedback, virtual joysticks, hidraw

Reviewed commit `5559a3d` (PR head), base `8e1e310` (main). 19 files,
+6930 / −402, 12 commits. Method: read the whole diff, build it two ways, run
the suite normally and under ASan+UBSan, and diff the behaviour against
upstream SDL 3.4.20 (`f00dc919`) and the kernel's own drivers.

**Verdict: do not merge as-is.** The code quality is high — the invariants are
documented, the divergences from SDL are named, the tests are real — but there
is one regression that breaks the most common controller on the platform, and
two pieces of the design defeat the stated goal of the PR (application-supplied
mappings, and enabling sensors). Details below, most severe first.

---

## 1. Blocking: the gyro rule turns every Xbox pad's right stick into a sensor

`src/SDL_joystick_evdev.c:405-407`

```c
if (has_rxyz) {
    sensor_axis[ABS_RX] = sensor_axis[ABS_RY] = sensor_axis[ABS_RZ] = true;
}
```

`has_rxyz` only means "the node has ABS_RX, RY and RZ". On `xpad`
(`drivers/input/joystick/xpad.c`, `xpad_abs` + `xpad_abs_triggers`) a wired
Xbox 360 pad exports exactly `ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ`,
with no `INPUT_PROP_ACCELEROMETER`. The rule fires, all three `ABS_R*` codes go
into `sensor_axis[]`, and they are then skipped by the axis loop
(`SDL_joystick_evdev.c:444`).

Consequence on the most common pad there is:

* the right stick stops generating `SDL_EVENT_GAMEPAD_AXIS_MOTION` —
  `gpad_axis[RIGHTX/RIGHTY]` stays `0xff`, so `SDL_GamepadHasAxis(RIGHTX)` is
  false, `SDL_GetGamepadAxis(RIGHTX)` returns 0, and any game using the right
  stick for the camera is unplayable;
* `SDL_GamepadHasSensor(gp, SDL_SENSOR_GYRO)` returns **true** on a pad that has
  no gyroscope, and `SDL_GetGamepadSensorData()` returns right-stick motion
  converted with the 1 deg/s default resolution.

The comment above the rule claims this matches SDL3, and SDL3's code does use
ABS_RX/RY/RZ for the gyro — but it reads **a different device node**
(`fd_sensor`, the paired sensor device, `linux/SDL_sysjoystick.c:1417-1446`),
never the pad's own node. This PR reads the pad's own node and inherits the
rule, which is why it is not the same thing. The accelerometer rule in the same
block was made safe (requires `INPUT_PROP_ACCELEROMETER`); the gyro rule was
not.

`tests/test_gamepad_sensors.c` cannot catch this: its "plain pad" fixture
declares only `ABS_X, ABS_Y` (line 174), so it never exercises the case that
matters. The one test that would have caught it, a real pad with a right stick,
is the common case.

Suggested fix: gate the gyro on something a real node only has when it really
carries an IMU — e.g. require `INPUT_PROP_ACCELEROMETER` for both, or require
the three `ABS_R*` axes to report a `resolution` (real IMU axes do; xpad leaves
it 0), and in doubt prefer keeping the axis. A right stick lost is a broken
gamepad; a gyro left undetected is only an unsupported feature. Then add the
xpad-shaped fixture to `test_gamepad_sensors.c`.

## 2. High: the mapping table is stored but never consulted

`SDL_gamepad_mapping.c` builds and validates a real table, and
`SDLOP_GamepadMappingForGUID()` is exported from the internal header — but the
only caller in the tree is `SDL_GetGamepadMappingForGUID()`. Gamepad mapping
for live devices is still the hard-coded `ABS_*` → axis table in
`sdloP_setup_gamepad()` (`src/SDL_joystick.c:277-312`), and
`SDL_GetGamepadMapping()` (`:1835`) still *synthesises* a string from that
table (`SDLOP_GamepadMappingString`, `:921`). `SDL_SetGamepadMapping()` stores
the caller's text and changes nothing about the device.

So the headline of issue #19, "an app that loads `gamecontrollerdb.txt` and
gets nothing", is still true in effect: an app that loads the community DB for
a pad whose axes are not in the built-in `ABS_*` table (the whole point of that
DB) still gets the built-in mapping. The PR body claims mappings now "reach a
device"; they reach the table, not the device.

This is either a much larger piece of work (a mapping-string parser feeding
`gpad_axis[]/gpad_button[]`, plus the GUID match on device add) or the claim
should be narrowed to "the database now stores what SDL3 stores, and applying
it is #23". The tests assert the table contract, which is fine, but nothing
asserts that a mapping changes what a device reports — and none could, since it
does not.

## 3. High: `SDL_SetGamepadSensorEnabled()` cannot enable anything, and the test asserts the divider

`SDL_SetGamepadSensorEnabled()` writes only the per-sensor flag
(`sensor->enabled`), and `SDLOP_JoystickSendSensor()` stores the sample but
gates the event on that flag. Nothing tells the backend. For evdev that is
harmless because the fd is always open — but the backend's own comment
(`:382`) and the test (`test_gamepad_sensors.c:358-372`, "disabling stops
events; the last sample stays readable") imply the sample only exists because
the device keeps streaming. Compare SDL3, where enabling
is what opens the sensor node (`LINUX_JoystickSetSensorsEnabled`,
`SDL_sysjoystick.c:1700-1725`) and a disabled sensor costs nothing. Here the
cost is paid unconditionally and the flag does nothing but hide events.

More importantly, the accelerometer test encodes a wrong expectation:

```c
CHECK(approx(acc[0], 16383.0f * 9.80665f),
      "ABS_X 16383 should be ~16383 g at 1 m/s^2/LSB, got %f", acc[0]);
```

`SDLOP_EVDEV_ACCEL_RES_DEFAULT` is `1.0f` "1 LSB = 1 m/s^2", so the result is
`160 476 m/s²`, i.e. ~16 000 g. On a real node the kernel reports
`resolution = 0` for many devices, so this default is what a real pad would
get, and the sensor would report a number ~1000× too large. The test does not
catch it because it was written from the code instead of from a physical
expectation. If the code is going to keep this default, the test should assert
something a human can check (`abs(acc) ≈ 9.8` at rest on a real device) or the
default should be a realistic scale (`2g * 9.80665 / 32768`, SDL3's own
normalisation).

## 4. Medium: the all-off build fails its own subsystem test

`cmake -DSDL_VIDEO=OFF -DSDL_WAYLAND=OFF -DSDL_X11=OFF -DSDL_KMSDRM=OFF
-DSDL_FBDEV=OFF -DSDL_OPENGL=OFF -DSDL_VULKAN=OFF -DSDL_JOYSTICK=OFF
-DSDL_HAPTIC=OFF -DSDL_SENSOR=OFF -DSDL_DIALOG=OFF` configures and builds
cleanly (verified), and `SDL_Init(SDL_INIT_HAPTIC)` correctly fails with "The
haptic subsystem is disabled in this build". But `test_dropin_compat` is
registered unconditionally and asserts that `SDL_Init(HAPTIC)` succeeds
(`tests/test_dropin_compat.c:338-339`), so that configuration fails its own
suite. Either gate the test on `SDL_HAPTIC` (the CMake file knows the answer)
or make the test assert the documented disabled behaviour.

Also from the same configuration: `SDL_FBDEV=OFF` drops
`src/video/fbdev/sdlop_fbdev.c` from the build, but `test_fbdev` and
`test_fbdev_device` are still registered and still force
`SDL_VIDEODRIVER=fbdev` / `SDLOP_FBDEV_PATH`, so they fail rather than skip
(`test_fbdev.c` skips in a plain run, but the ctest environment sets
`SDLOP_FBDEV_DUMP`, so the skip path is not taken). Registered tests should
follow the switches, as `test_gl`/`test_vulkan` already do.

## 5. Medium: what the hidraw backend actually delivers

The transport (`open`/`write`/`read`) is honestly flagged as unexercised; that
is fine. What is not flagged is that the path *around* it delivers less than
the parser decodes:

* **Sensors over hidraw are announced but never fed.** `SDLOP_HidrawCreateJoystick()`
  sets `desc.num_sensors = 2` by hand and leaves `desc.sensor_codes`
  zeroed. `SDLOP_JoystickAddDevice` then copies `sensor_codes` into the
  sensor (surviving the `realloc` only by luck — see §6). No consumer of
  `sensor_codes` exists in the transport (evdev uses it; hidraw dispatches by
  `SDL_SensorType`), and `hidraw_dispatch()` does call `SDLOP_JoystickSendSensor`,
  so events do flow — but `SDL_SetGamepadSensorEnabled()` still never reaches
  the pad, and the DS4/DS5 stream is not reduced while the sensor is off.
* **Touchpad pressure is invented**: `hidraw_dispatch()` sends
  `st->touch[f].down ? 1.0f : 0.0f`. `SDLop_PS_Touch` has no pressure field;
  the DualShock reports a real one. Apps that use pressure get a binary value.
* **`desc.num_buttons = SDL_GAMEPAD_BUTTON_COUNT`** is set for every model, so
  the Edge's paddles are "present" even on a plain DS5 — the inverse of the
  problem the last commit fixed in the parser. `hidraw_dispatch()` then sends
  all of them each report.
* **Re-scan pressure**: `SDLOP_HIDRAW_RESCAN_NS` is 3 s and `SDLOP_HIDRAW_MAX_DEVICES`
  is 16, which means up to 5 `opendir` + 16 `fopen`/`read` per second forever,
  on the input pump path, for a device set that essentially never changes.
  evdev's scan is mtime-gated for exactly this reason (`scan_devices`); hidraw
  could watch `/sys/class/hidraw` with the existing inotify fd instead.

## 6. Low: `SDLOP_JoystickAddDevice` can silently drop sensor codes

```c
for (i = 0; i < desc->num_sensors && i < 4; ++i) {
    SDLOP_JoystickAddSensor(j, desc->sensor_types[i], desc->sensor_rate);
    SDL_memcpy(j->sensors[i].codes, desc->sensor_codes[i], sizeof(j->sensors[i].codes));
}
```

Two problems: `j->sensors[i]` is indexed by the *description* slot but
`SDLOP_JoystickAddSensor()` appends to a list shared with any sensor added
earlier; today nothing is added earlier, so it works, but the invariant is
"indexes happen to line up". And `SDLOP_JoystickAddSensor()` returns `void`,
swallowing `realloc` failure — in that case `j->sensors` is unchanged while the
memcpy writes past the end of what is allocated. Returning a bool (or copying
through the pointer the add returned) makes both go away.

## 7. Low: the evdev rumble path is shared mutable state on a global fd

`sdlop_joystick_rumble_impl` is one function pointer for the whole process, and
`evdev_rumble()` uses `dev->ff_effect_id`, so per-device state is fine — but
the effect is never erased: a stop is `EV_FF` value 0 with the same id, and the
handle stays uploaded until the device is removed. There is no
`EVIOCRMFF` on removal, so a rumble still playing when the joystick is closed
keeps the kernel effect allocated. Minor, but the `ff_effect_id` is also reused
across a device that comes back at a different path (it is not, `dev` is
reallocated), so only the leak matters.

Also worth noting in the same function: `duration_ms > 0xFFFF` is clamped, and
`duration_ms == 0` means "until stopped" — matching SDL3. But SDL3 sends
`SDL_MAX_RUMBLE_DURATION_MS` for FF_SINE with an explicit stop event, and many
evdev stacks require `replay.delay = 0` explicitly. `SDL_zero(effect)` covers
the delay, so this is only a note.

## 8. Notes worth keeping

* The three `return SDL_SetError(...)` int-path fixes found "on the way"
  (`SDL_AddGamepadMapping`, `SDL_AddGamepadMappingsFromFile`,
  `SDL_SetGamepadMapping`) are real: `SDL_SetError` returns false, so the old
  code returned 0 for a rejected mapping, which SDL3 documents as "updated an
  existing mapping". Good catch.
* Rejecting the `default` pseudo-GUID and validating bindings at add time are
  defensible divergences and are documented at the top of the file. The
  `xinput` pseudo-GUID collapses to the all-zero GUID, which can then collide
  with a real all-zero GUID mapping; SDL3 keeps a separate entry. Low risk,
  worth a comment.
* `SDL_GetGamepadMappings()` returns a `calloc`'d NULL-terminated array even
  when empty, and frees correctly on partial failure. That matches SDL3.
* The virtual joystick work (commit 5) is the strongest part of the PR: it
  reuses `SDLOP_JoystickAddDevice` rather than a parallel path, handles the
  detach-while-updating use-after-free it found in itself, and its test needs
  no privileges. `SDL_SendJoystickVirtualSensorData()` is still a stub, so a
  virtual device with `nsensors > 0` announces sensors it can never feed —
  same gap as §3, and worth either implementing or documenting.
* The CRC check against an independently computed constant (`0eaa90a9`),
  mutation testing of the builders, and pinning the DS5 vs DS4 gyro scale
  difference (1024 vs 16) are exactly the kind of test that catches a copied
  struct offset. Nothing else in the tree is tested this way.

## Verification performed for this audit

| What | Result |
| --- | --- |
| Build, video-less (`SDL_VIDEO/WAYLAND/X11/KMSDRM/FBDEV/OPENGL/VULKAN=OFF`) | clean |
| Build, all subsystems off (incl. `SDL_JOYSTICK=OFF`) | clean; 1145 KB vs 1733 KB |
| `ctest -j2`, video-less | 40/43; failures `test_web`, `test_fbdev`, `test_fbdev_device` |
| `ctest -j1` under ASan+UBSan (Debug) | same three; no sanitizer reports, no leaks in the new tests |
| `test_gamepad_mapping`, `test_virtual_joystick`, `test_hidraw_ps`, `test_hidraw_conn` | pass, incl. under ASan+UBSan |
| `test_gamepad_sensors` / `test_gamepad_rumble` / `test_evdev_uinput` | skipped (no `/dev/uinput` in this environment) |
| `test_dropin_compat` in the all-off build | **fails** (§4) |
| SDL 3.4.20 source diff for sensor/FF/mapping semantics | §1, §2, §3 confirmed against `SDL_sysjoystick.c`, `SDL_gamepad.c`, `SDL_hidapi_ps4/ps5.c` |
| xpad `ABS_*` layout | §1 confirmed against `drivers/input/joystick/xpad.c` v6.6 |

The uinput-based tests are the ones that would settle §1 and §3 on real
hardware shapes; they were skipped here, so a reviewer with `/dev/uinput`
should add the xpad-shaped fixture before merging.

## Suggested order of work

1. Fix §1 (one-line rule + a fixture) — it is a regression, not a gap.
2. Decide §2: either wire the table into device setup, or re-scope the PR body
   and file the follow-up. Right now the title promises more than the diff does.
3. Fix §3's test expectation and the acceleration default.
4. §4: gate `test_dropin_compat`, `test_fbdev*` on the switches.
5. §5/§6: decide whether the hidraw sensor/touchpad/button surface ships as-is
   with the caveat in the PR body, or is trimmed to what is fed.
