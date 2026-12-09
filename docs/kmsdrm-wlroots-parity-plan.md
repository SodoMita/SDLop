# KMSDRM / wlroots parity plan

## Scope and references

This document records the comparison of SDLop's KMSDRM driver with wlroots,
the freeze root causes it exposed, and the remediation status.

Comparison sources (analysis only, nothing in `/tmp` is required to build):

- wlroots `0.20.2`, commit `d783533489e1f75d6886c2ab5c5960090ef268f8`
  (`/tmp/wlroots`): `backend/session/session.c`, `backend/drm/backend.c`,
  `backend/drm/drm.c`, `backend/drm/atomic.c`, `backend/drm/legacy.c`,
  `types/output/output.c`.
- Upstream SDL3 KMSDRM (`/tmp/SDL_kmsdrmvideo.c`) for the VT callback model.

The repository has no DRM device in CI; KMSDRM changes are build-tested here
and must be validated on real hardware (VT switch, hotplug, Vulkan/GL) before
being considered field-proven.

## Architectural difference

| Area | wlroots 0.20.2 | SDLop before this plan |
|---|---|---|
| VT / session | libseat owns VT switching. `handle_disable_seat` sets `session->active = false`, emits `active`, then calls `libseat_disable_seat()` to acknowledge (`backend/session/session.c:30-35`). The DRM backend destroys connected outputs on pause and rescans on resume (`backend/drm/backend.c:107-128`). | Hand-rolled `VT_PROCESS`, `KDSKBMODE K_OFF`, `KDSETMODE KD_GRAPHICS`, self-pipe signals, and `VT_RELDISP`. Release/acquire only run from `kmsdrm_PumpEvents()`. |
| Waiting for the app | The pause path never waits for a pageflip, a frame, or EGL/GBM teardown. | `kmsdrm_vt_release()` waited up to 500 ms per window for a flip and destroyed all GL surfaces **before** `VT_RELDISP(1)`. |
| Commit gating | Commits are refused while `!session->active` (`backend/drm/drm.c:930-932`). | Only the software/GL present entry points checked `vt_active`; cursor, atomic, and hotplug paths did not. |
| Flip lifetime | A heap `wlr_drm_page_flip` per commit, matched by CRTC id; a second nonblocking commit is refused while `conn->pending_page_flip` is set (`drm.c:992-996`, `2013-2016`). Output destruction detaches the connector from any pending flip (`drm.c:1252`). | One `bool waiting_for_flip` per window used as the kernel cookie. A timeout cleared the bool but left the kernel flip (and its pointer) live. A late event could clear a newer flip or write into freed window memory. |
| Modeset vs flip | Separate test/modeset/flip commits; `ALLOW_MODESET` only for reconfiguration; only changed state is committed (`backend/drm/atomic.c:588-596`). | Every atomic flip re-sent `CRTC_ID`, `MODE_ID`, `ACTIVE`, and all plane properties without `ALLOW_MODESET`. After a VT switch/hotplug this failed `EINVAL`, permanently disabling atomic. |
| Resume | Rescan connectors; the compositor recreates outputs and repaints. | Kept windows, cleared `crtc_programmed`, refreshed cursors, sent `EXPOSED`. |

## Why SDLop froze

1. **The VT switch could not complete until the app pumped events.** With
   `VT_PROCESS`, the kernel blocks in `VT_RELDISP` until the process
   acknowledges. SDLop only acknowledged in `SDL_PumpEvents()`.
   `Ctrl+Alt+Fn` from the evdev worker only calls `VT_ACTIVATE`; an app blocked
   in a long frame, `SDL_Delay`, or a render thread kept the console waiting
   indefinitely.
2. **Even a responsive app acknowledged late.** Before `VT_RELDISP(1)` SDLop
   waited for pageflips, tore down EGL/GBM, and hid every cursor. A stuck flip
   cost 500 ms per window plus teardown, with the whole VT switch stalled.
3. **Flip timeouts left live kernel flips.** Clearing `waiting_for_flip` on
   timeout abandoned the kernel's cookie while keeping the event pending. The
   next flip reused the same bool; the late event then cleared the *new* flip,
   allowing buffer reuse while still scanned out, `EBUSY` retries against a
   pending flip, and blocking `SetCrtc` fallbacks over a live flip. A window
   destroyed after a timeout could be freed while the kernel still held the
   cookie, producing a use-after-free in the flip handler.
4. **`vt_active` and master state were optimistic.** It was set to true in
   `kmsdrm_Init()` before VT setup, so a refused or not-yet-acquired VT still
   presented. Acquire ignored `drmSetMaster()` failure. `K_OFF` and signal
   installation could fail without disabling presentation.

## Implemented changes

### 1. Non-blocking VT release acknowledgment

`kmsdrm_vt_release()` (`src/video/kmsdrm/sdlop_kmsdrm.c`) now:

- sets `vt_active = false` first,
- hides cursors, marks windows for reprogramming, drops DRM master, restores
  the console, and calls `VT_RELDISP(1)` with **no flip wait and no GL/GBM
  teardown**,
- only reaps already-completed flip cookies after the ack.

GBM/EGL surfaces are kept intact and reused on switch-back. `GL_SwapBuffers`
and the software present path return immediately while `vt_active == false`,
so nothing touches the CRTC or front buffers during the switch. Acquire arms
an `EXPOSED` event so the app repaints.

### 2. Per-flip cookie objects and a pending-flip guard

`KMSDRM_Flip` (`src/video/kmsdrm/sdlop_kmsdrm.h`) owns the `done` state, CRTC
id, and a window pointer. The kernel cookie is the flip object, never a bool.

- `KMSDRM_QueueFlip()` allocates the cookie and refuses with `EBUSY` while the
  window already has a flip pending (the wlroots `pending_page_flip` guard).
- `KMSDRM_FlipHandler()` only marks `done`; it never frees memory.
- `KMSDRM_WaitPageflip()` waits on that object, frees it on success, and on
  timeout/error keeps it pending instead of claiming the flip was lost.
- Abandoned flips stay on `vid->flips`; `kmsdrm_flip_reap()` releases their
  window resources only after the event arrives, so a late event cannot write
  into freed memory. `kmsdrm_flip_drain()` handles shutdown when no more
  events can arrive.
- Present paths no longer advance scanout buffers, run a blocking modeset, or
  fall back while a flip is still pending.

### 3. Truthful VT/master state

- `kmsdrm_Init()` determines `vt_active` **after** `kmsdrm_vt_init()`, from the
  active VT number (or `false` when a VT is already owned by another program).
- `kmsdrm_vt_acquire()` does not claim an active VT when `drmSetMaster()`
  fails; it sets `vt_acquire_pending` and `kmsdrm_PumpEvents()` retries the
  master handover before allowing presents.
- `kmsdrm_ensure_master()` now checks `drmSetMaster()`'s return (treating
  `EINVAL` as "already master") and is shared with the GL path, which
  previously never recovered master.
- VT signals are not claimed when the calling thread blocks them for
  `sigwait()`, and `sig_atomic_t` backup flags make a full signal pipe unable
  to lose a release/acquire request.
- All early `kmsdrm_vt_init()` failure paths now close the console fd.

### 4. Atomic modeset / flip separation

`KMSDRM_AtomicFlip()` now commits only the primary plane's `FB_ID` and
geometry. Modesets remain in `KMSDRM_AtomicModeset()` with `ALLOW_MODESET`.
A transient `EINVAL` from a flip now falls back to a full modeset without
permanently disabling atomic or `no_flip`; only a rejected modeset latches
atomic off, and only a rejected legacy flip latches `no_flip`.

### 5. Hotplug display lifetime

- `kmsdrm_teardown_display()` detaches live windows (`windata->display = NULL`)
  before freeing connector/CRTC, so a retired slot cannot be silently reused
  by a window sized for a different connector.
- Slot reuse skips retired slots still referenced by a window.
- Window creation, show, mode changes, and `SetWindowPosition()` now handle a
  disconnected/null display and map displays by id rather than by index.
- Hotplug scanning is skipped while `vt_active == false`.

### 6. Cursor and Vulkan coordination

- Hardware cursor show/move and GBM-assisted master recovery are gated on
  `vt_active`; hiding the cursor is still allowed during VT release.
- GL swaps are skipped entirely while switched away.
- Native Vulkan surface creation chooses the VK display matching the window's
  KMS connector name (falling back to its display index) instead of always
  using display 0.
- `kmsdrm_GetEventFD()` now returns an epoll fd registering both the VT signal
  pipe and the DRM fd, so pageflip completions wake `SDL_WaitEventTimeout()`
  immediately instead of waiting for the next 10 ms polling tick.
- `KMSDRM_GL_MakeCurrent()` refuses windows whose display was detached by a
  hotplug and waits for a pending flip before recreating GBM surfaces.
- Post-merge portability fix: the non-Linux VT stubs now match the
  `bool kmsdrm_vt_init()` signature and provide the symbols used by the shared
  event path; epoll wake setup is Linux-only.
- Hotplug-detached windows (`windata->display == NULL`) no longer crash in
  `kmsdrm_SetWindowClearColor()` or the cursor-move part of `PumpEvents()`.
- A flip that already timed out is re-checked non-blocking on later waits,
  so present paths report the pending flip instead of stalling for the full
  timeout on every frame.

## Remaining gaps

These are deliberately **not** implemented in this pass:

1. **libseat integration.** wlroots removes process-signal delivery entirely.
   SDLop still uses `VT_PROCESS` with a self-pipe. The backup flags and
   blocked-signal check remove the known loss modes, but a true libseat session
   is the robust long-term fix and is a larger architectural change.
2. **DRM fd in the event wait set — resolved.** `kmsdrm_GetEventFD()` exposes
   an epoll fd covering both the VT pipe and the DRM fd. Flip completions are
   drained by `kmsdrm_PumpEvents()` as before, but now wake the event loop
   directly. No poller thread is needed.
3. **Native Vulkan WSI master handover.** The driver still drops master when a
   Vulkan window is created and cannot control the WSI's own DRM fd.
   `SDLOP_KMSDRM_KEEP_MASTER=1` avoids the handover; otherwise VT switching
   during native presentation still depends on the Vulkan driver's own VT
   handling.
4. **Atomic `TEST_ONLY` validation.** Not added per flip (it would double the
   ioctl count). Recovery now uses the full `ALLOW_MODESET` path instead,
   which is the important behavioral fix.
5. **Hardware validation.** No DRM device is available in CI. On real hardware
   check: Ctrl+Alt+Fn away/back with a stuck flip, multiple windows, GL and
   Vulkan offload, connector unplug/replug, and a program that never pumps
   events.

## Verification performed

- `cmake --build build -j4` and `cmake --build build-asan -j4`: all targets
  built with no new warnings from `sdlop_kmsdrm.c`, `sdlop_kmsdrm_gl.c`,
  `sdlop_kmsdrm_atomic.c`, or `sdlop_kmsdrm_vulkan.c`.
- `ctest --test-dir build -j4`: 102/102 tests passed on the first run.
  Subsequent runs in the same session hit host-specific X11/NVIDIA failures
  (`test_core` clipboard state, X11 layout/GLX checks, and a `test_vulkan`
  segfault inside `libGLX_nvidia` during `vkCreateDevice`). Disabling the
  KMSDRM epoll change did not change those results, so they are environmental
  and unrelated to this plan.
- No runtime DRM test was possible in this environment (see above).
