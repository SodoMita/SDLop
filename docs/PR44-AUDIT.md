# Audit of PR #44 — "Add an ohos video backend: HarmonyOS/OpenHarmony without evdev"

**Verdict: Request changes. Do not merge yet.** The design is sound and the
honesty about verification state in `docs/harmonyos-status.md` is good, but
three blockers are demonstrable *without* any emulator or device, and an
emulator session today would hit the first one before the first frame. The
emulator is needed for the runtime layer — it is not a substitute for fixing
these, and fixing these does not need it.

Head: `21c6a2e` on `arena/ba90c69f-sdlop` (2 commits, +4589/−11, 26 files).
Method: cloned the PR branch, re-ran its own gate, syntax-checked every file
in the CMake OHOS branch, compiled that branch to objects and inspected the
undefined-symbol table, and read the new C code against the fetched platform
headers. No cross-compile, no emulator run (see §Emulator).

---

## Blockers

### B1. The OHOS CMake branch does not link — 41 internal symbols undefined

The `if(OHOS)` source list (`CMakeLists.txt:953+`) includes `src/SDL_desktop.c`,
`src/SDL_dialog.c`, `src/SDL_ime_dbus.c` (line 1028) and `src/SDL_gamepad.c`,
but neither the D-Bus transport/stub nor the gamepad mapping file that every
other branch carries:

- Android (lines ~849, 884) carries `src/SDL_gamepad_mapping.c` and
  `src/internal/sdlop_dbus_stub_android.c`; the OHOS list carries neither.
- Compiling all 89 files in the OHOS branch to host objects with `-D__OHOS__`
  and diffing defined vs. undefined `SDLOP_*`/`SDLop_*` symbols leaves exactly
  **38 `SDLOP_DBus_*`** symbols (from `SDL_desktop.c`, `SDL_dialog.c`,
  `SDL_ime_dbus.c`, `SDL_events.c`, `SDL_video.c`) and **3 gamepad-mapping**
  symbols (`SDLOP_GamepadMappingForGUID/Lookup/Text`, from `SDL_gamepad.c` et al.)
  with no provider in the branch.
- The branch comment (`CMakeLists.txt:944`) says "no dbus", which is the intent —
  but the stub was never wired: `src/internal/sdlop_dbus_stub_android.c:19` is
  `#ifdef __ANDROID__` only, and `src/SDL_ime_dbus.c:41`'s stub condition is
  `_WIN32 || __ANDROID__ || SDLOP_WEB`, also without `__OHOS__`. Adding the stub
  file to the list alone would produce an empty TU.

Fix shape (Android precedent): add `src/SDL_gamepad_mapping.c`; extend both
guards above to `__OHOS__` and add the stub file. This is exactly the failure
mode the Android branch comment warns about ("every consumer fails at link
time"), and the host `-fsyntax-only` gate cannot see it — see B3.

### B2. `OHNativeWindow` refcount contract is broken in both directions

`SDLOP_OHOS_GetWindowNativeWindow()` (`sdlop_ohos_window.c:179-189`) has two
return paths with opposite ownership:

- window data present → returns a **borrowed** pointer (no reference taken);
- fallback → returns `SDLOP_OHOS_AcquireNativeWindow()`, which **does** take a
  reference (`sdlop_ohos_window.c:82-94`).

Both callers unreference unconditionally — GL at `sdlop_ohos_opengl.c:165,178,192`,
Vulkan at `sdlop_ohos_vulkan.c:67,75,87`. On the common path (surface already
refreshed into the window data) every `GL_EnsureSurface`/`Vulkan_CreateSurface`
call therefore drops a reference it never took — i.e. it steals the window
data's / shared state's reference. Repeated calls (every resize/`MakeCurrent`
cycle that recreates the surface) ratchet the count down towards a premature
free while `sdlop_ohos.native_window` still points at the object. This also
defeats the careful lifetime ordering in `SDLOP_OHOS_RefreshWindowSurface`
(GL retired before the window reference drops), which the code relies on to
keep the object alive between `DetachSurface` and the next pump.

Two further leaks in the same contract:

- `SDLOP_OHOS_AttachSurface` (`sdlop_ohos_window.c:54-63`): references `raw`
  (+1), installs it, then unreferences the old pointer only `if (old != raw)`.
  An `OnSurfaceChanged` re-attaching the *same* window (the normal rotation
  case) leaks one reference per event.
- `SDLOP_OHOS_RefreshWindowSurface` (`:164-167`): `next` comes from
  `AcquireNativeWindow()` (already +1), and the `next == data->native_window`
  early return leaks that acquire.

(The Vulkan file's own comment at `:52-55` says the reference "is released when
the window data is retired", while the code releases it immediately — the
contract was never pinned down.) Suggested fix: make `GetWindowNativeWindow`
always return an owned reference (reference the borrowed path too), document
it in the header, and drop both early-return leaks.

### B3. The compile gate is non-deterministic and currently red on a fresh fetch

Re-running `tests/run_ohos_compile_check.sh` from a clean `external/` today:

- **6 of the 22 files FAIL, 1512 errors**, all inside the fetched headers
  (`unknown type name 'ArkUI_ErrorCode'`).
- Root cause, verified locally: `tools/fetch_ohos_headers.sh:183-185` resolves
  the include closure by *basename* — `find … -name "$base" | head -1`.
  `error_code.h` exists in several kits; on this machine it installed
  `filemanagement/fileio/include/error_code.h` (FileManagement kit) where ArkUI's
  `arkui/ace_engine/native/error_code.h` (which defines `ArkUI_ErrorCode` and is
  what `native_type.h` includes) was needed. `find` order is filesystem-dependent,
  so the gate passes on one machine and fails on another.
- `probe_ok()` (`fetch_ohos_headers.sh:80-82`) only checks that no file is
  *missing* (`probe_missing` greps for "No such file"); a header set that doesn't
  parse still returns "ok" and the script exits 0. The gate thus reports success
  at fetch time and failure at compile time, with no diagnostic pointing at the
  fetch step.
- The download is unpinned `master` (`fetch_ohos_headers.sh:150`, no commit, no
  checksum), so even a correct closure rots silently as upstream moves.
  `probe_missing`'s grep also only matches gcc's diagnostic wording, not clang's.

The PR code itself is not at fault here: copying the correct `error_code.h`
over the wrongly-fetched one makes all 22 gate files pass clean, and all 89
files in the CMake OHOS branch syntax-check on the host. But the ✅ rows in
`docs/harmonyos-status.md` and the PR description ("all 22 … type-check clean")
describe a machine- and date-specific outcome of a heuristic script, not a
property of the tree. Pin the `interface_sdk_c` ref + hash, disambiguate
basenames by expected path (or fail loudly on collision), and make `probe_ok`
an actual compile, not a missing-file check.

### B4. `window_mutex` is locked before it is initialized, on the exact race the code claims to handle

`SDL_OnSurfaceCreated` (`sdlop_ohos_napi.c:193-211`) calls
`SDLOP_OHOS_AttachSurface()` at line 198 — which locks `window_mutex`
(`sdlop_ohos_window.c:57`) — and only then calls `SDLOP_OHOS_InitRuntime()`
(line 201), which is what `pthread_mutex_init`s it (`sdlop_ohos.c`). The comment
at line 201 says this is for "the app thread may not have reached ohos_Init yet",
but if the ArkUI callback wins that race, the mutex is used uninitialized and
InitRuntime may then initialize it while held. It works in practice only because
a zeroed `pthread_mutex_t` happens to behave as a normal mutex on musl. Fix:
call `SDLOP_OHOS_InitRuntime()` first in `OnSurfaceCreated` (and defensively in
`OnSurfaceChanged`/`OnSurfaceDestroyed`, which use the mutex with no init call
at all). The `runtime_ready` guard in `SDLOP_OHOS_PushEvent` shows the pattern
was understood for the ring; the mutex was missed.

---

## Major findings

- **EGL retry writes the wrong attribute slot.** In `ohos_gl_choose_config`
  (`sdlop_ohos_opengl.c:137`), the relax-and-retry sets `attribs[5] =
  EGL_OPENGL_ES2_BIT`. Index 5 is the *value of `EGL_COLOR_BUFFER_TYPE`*
  (`EGL_RGB_BUFFER` was written at index 5); the renderable-type bit that the
  comment intends to relax is at index 3. The retry therefore corrupts the
  colour-buffer type and keeps requesting ES3 — it cannot succeed as written.
- **`SDLOP_OHOS_GL_EnsureSurface` validates size, not identity**
  (`sdlop_ohos_opengl.c:164-167`). After a surface replacement at the *same*
  size (rotation round-trip, background/foreground), it returns the EGL surface
  bound to the previous `OHNativeWindow` as valid, unless the pump's
  `RefreshWindowSurface` happens to retire it first. The `MakeCurrent` comment
  claims recreation is handled there; it is only handled when `gl.surface` was
  retired. Track the native-window pointer the EGL surface was created from and
  compare.
- **Threading rule is violated in `SDLOP_OHOS_SetWindowId`.** The backend's
  stated rule is "no SDL/shared-state access on the ArkUI thread, data only"
  (`sdlop_ohos_internal.h`). `SetWindowId` is called from NAPI on the ArkUI
  thread and reads `sdlop_ohos.window` and `window->flags` unsynchronized while
  the app thread creates/destroys/mutates that window — a data race and a
  potential use-after-free on window destroy. Carry the fullscreen intent as an
  atomic in shared state (set by the app-thread driver) instead.
- **Touch: unknown action becomes CANCEL.** `ohos_touch_action`
  (`sdlop_ohos_napi.c`) maps `default:` to `SDLOP_OHOS_ACT_CANCEL`, so any
  point type the switch doesn't enumerate (e.g. existing fingers re-reported
  during a new finger's DOWN) actively cancels that finger. Unknown should be
  dropped, not cancelled. Related: touch and mouse events discard the OS
  `timeStamp`/`timestamp` fields the structs carry, while key events use theirs
  — as if nanoseconds. `docs/harmonyos-status.md` says OH timestamps are "copied
  into the ring but not used unless nonzero", which is not what the code does
  for keys. Pick one behaviour; device-check the units.
- **Key-repeat story contradicts itself in three places.** `sdlop_ohos.c` says
  ArkUI delivers repeat as a fresh DOWN "carrying LONG_PRESS" and the bit "comes
  straight from the event"; `sdlop_ohos_napi.c` sets `data2 = 0` unconditionally
  ("no repeat bit"); the status doc says repeat does not exist in this NDK. Actual
  behaviour: repeat is always false. If the platform instead delivers repeated
  DOWN/UP pairs for a held key, apps see key bounce (down/up/down…). The status
  doc lists this as a device check; the two code comments should be made to
  agree with it and each other meanwhile.
- **Clipboard `HasData` over-claims text.** `SDLOP_OHOS_HasClipboardData`
  returns `HasType("text/plain") || HasData(...)` (`sdlop_ohos_clipboard.c`),
  i.e. `SDL_HasClipboardText()` is true when the clipboard holds an image.
  `HasType` alone is the truthful metadata answer (permission-free, per the
  file's own comment).
- **False success on window-manager calls.** `SDLOP_OHOS_SetSystemBars`
  returns `true` even when both `OH_WindowManager_*` calls fail (verbose log
  only), so `SDL_SetWindowFullscreen` reports success unconditionally;
  `SDLOP_OHOS_SetKeepScreenOn` returns `true` with unknown window id but,
  unlike the fullscreen path, is never replayed when the id arrives.

## Minor findings

- `ohos_gl_reset()` is dead code (never called; `ohos_Quit` never resets GL
  state). It only warns under `-c`, not under the gate's `-fsyntax-only`, which
  is also why the gate's "-Wall -Wextra clean" claim is narrower than it looks:
  `-fsyntax-only` suppresses unused-function warnings (verified locally).
- OHOS `x = SDLOP_NO_POS` hover is fine, but focus-loss zeroes
  `ohos_mouse_buttons` without sending button-ups, and background/surface-destroy
  send no finger-up/key-up — state can stick across a background round-trip.
- Density is sampled once at `ohos_Init` and cached; foldable/display changes
  never refresh it, so the logical-size derivation in the `SURFACE_CHANGED`
  handler goes stale.
- `SDLOP_RawInputTestFeed`/`…TestAddDevice` are declared unguarded in
  `sdlop_internal.h` but only defined in the evdev TU — enabling tests on OHOS
  would fail to link (the documented build disables tests, so this is latent).
- The CMake comment says memfd/shm/iconv are "probed"; they are hardcoded to 0.
  Harmless, but the comment describes a mechanism that isn't there.
- Keymap covers 162 of 330 `KEY_*` enumerators (by design for CJK/media keys,
  but e.g. `KEY_PLAY`/`KEY_STOP` have obvious SDL destinations and aren't
  mentioned in the deliberate-unmapped list).
- `.gitattributes` gains a trailing blank line and nothing else — noise.
- The app thread parks forever after `SDL_main` returns (documented PvZ
  workaround), which also means a destroy→recreate page cycle can never
  relaunch the app (`main_started` is once-per-process). Worth stating in the
  status doc's known-missing list, since it bounds what an emulator lifecycle
  test can ever pass.

## What looks right

- The `SDLOP_HAVE_EVDEV` split is the correct cut: kernel-ABI sites converted,
  POSIX facilities on OHOS kept, sensor fallbacks now keyed off the right macro,
  and the affected core files compile identically without `__OHOS__` (re-verified).
- `SDL_PLATFORM_OPENHARMONY` + `#undef SDL_PLATFORM_LINUX` mirrors upstream, and
  the `gen_headers.py` patch fails loudly if its anchor disappears.
- The raw-input stub is complete for library linking and refuses honestly.
- Every `OH_*` symbol the branch references is `@since ≤ 15` in the fetched
  headers except `LockCursor`/`UnlockCursor` (22), which are compile-gated by
  the CMake probe — the API-floor discipline in the docs is real.
- The callback-thread design (read on ArkUI thread, push plain data to the SPSC
  ring, translate on the app thread, wake-drain-before-ring ordering) matches
  the Android backend's proven shape.
- The status doc's unverified list is unusually candid — the problem is only
  that three of its ✅/implicit claims (gate reproducibility, "implemented"
  README row, linkability) are ahead of the code.

---

## The emulator question

**Short answer: most of this audit did not need one, and the blockers above
must be fixed before an emulator would get past "first frame".** After that, an
emulator is a legitimate and probably necessary step before merging — with
clear limits.

What an emulator *can* settle (the status doc's five checks, plus the findings
above): surface created/changed/destroyed lifecycle and size reporting,
rotation → resize/density events, finger coordinates inside the window
(incl. the second-finger-landing case in B-adjacent touch handling), wheel
sign, held-key repeat behaviour, `SDL_GL_SwapWindow` returning and producing
non-black output at all, and a stress loop of background/foreground/rotate to
shake out B2's refcount ratchet.

What it *cannot* settle: anything GPU-specific to real Huawei silicon
(Maleoon GLES/Vulkan presentation, the reported black-output/sync issues —
the PR's own research doc flags these), the HarmonyOS NEXT permission model
for pasteboard reads, physical-keyboard scancodes, real touch hardware
pressure/multi-touch reporting, or the non-Linux kernel paths. Those need a
real device regardless of emulator results.

Availability, from what is actually out there:

- The **official DevEco HarmonyOS NEXT phone emulator** is not freely usable
  from outside China today: developers report the phone/tablet images and
  Cloud Debugging are gated behind manual account whitelisting via a support
  ticket, with only wearable emulators visible by default
  ([Huawei Developer forums](https://forums.developer.huawei.com/forumPortal/en/topic/0201214236253765063)).
- **OpenHarmony QEMU images are downloadable globally**, e.g. the
  community `harmony-contrib/ohos-qemu` standard-system images
  ([github.com/harmony-contrib/ohos-qemu](https://github.com/harmony-contrib/ohos-qemu))
  and the Oniro emulator based on OpenHarmony 7.0, which explicitly accepts
  unsigned HAPs ([device_board_oniro v7.0.5](https://github.com/eclipse-oniro4openharmony/device_board_oniro/releases/tag/v7.0.5)).
  These run on KVM/HVF — software-emulation (TCG) fallback is reported too slow
  to boot reliably, so a hypervisor-capable host is required
  ([cargo-ohos docs](https://lib.rs/crates/cargo-ohos)).
- The PR's own research doc already reaches the same conclusion ("no emulator
  in CI … Oniro's OpenHarmony emulator … good for booting the OS, less good for
  ArkUI app input", `docs/harmonyos-research.md` §10), which is worth updating
  with the QEMU options above now that they exist as maintained downloads.

This sandbox cannot run any of it (no `/dev/kvm`, 2 cores, 1.9 GB RAM), and
there is no OHOS NDK here either — but neither was needed for the findings
above, which is the point: **sequence the work as (1) fix B1–B4, (2) cross-build
with the public SDK on a CI runner and add an `nm -u` allowlist gate — the
object-level check in B1 can run anywhere, no NDK required — (3) emulator smoke
test with an OpenHarmony QEMU image once the missing `src/main/ohos/` entry
seam and ArkTS template exist (an emulator cannot test a HAP that cannot be
built), (4) real-device session for the five listed checks.**

Suggested emulator/device session, in addition to the status doc's five:
a 100× rotate/background/foreground loop with an EGL context alive (B2),
second-finger landing during an active drag (touch unknown-action),
wheel-direction A/B against a known-good app, held-key capture of the raw
event sequence, and `SDL_HasClipboardText()` with a non-text clipboard (M-clipboard).

---

## Reproduction notes (all on the PR head, host Linux sandbox)

```sh
git clone https://github.com/SodoMita/SDLop.git && cd SDLop
git fetch origin arena/ba90c69f-sdlop && git checkout arena/ba90c69f-sdlop

tests/run_ohos_compile_check.sh
#   → 6 FAILED (sdlop_ohos*.c, sdlop_ohos_napi.c), ~1512 errors, all
#     "unknown type name 'ArkUI_ErrorCode'" in fetched headers.
#   → external/ohos-headers/error_code.h is the FileManagement-kit header;
#     replacing it with arkui/ace_engine/native/error_code.h from the same
#     download makes all 22 pass. (Diagnosis only — not a fix.)

# Link-completeness without an NDK: compile the CMake OHOS source list to
# objects with -D__OHOS__ -DSDLop_VIDEO_OHOS=1, then diff nm defined vs
# undefined SDLOP_*/SDLop_* symbols → 38 SDLOP_DBus_* + 3 gamepad-mapping
# symbols undefined (B1).

# All 89 files in the OHOS CMake list syntax-check clean on the host once
# the header fetch is corrected; the gate's 22-file list is a subset.
# No OHOS NDK, no /dev/kvm in this sandbox: cross-compile and emulator
# runs were not possible here and remain outstanding (§Emulator).
```
