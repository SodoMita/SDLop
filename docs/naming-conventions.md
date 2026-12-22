# Symbol naming conventions

SDLop is usually linked **statically**, so every non-`static` symbol in the
archive shares a namespace with the host application. Two globals with the
same name in different objects are a link error (or worse, silent
interposition), so internal symbols must be namespaced just as carefully as
the public API. The shared library does not have this problem — its version
script exports only `SDL_*`/`SDLop_*` and hides everything else
(`local: *`) — but the static archive exposes every defined global.

Before the one-topic-per-file splits, most driver/core state was `static`
inside a single translation unit and cost nothing. Splitting moved that
state into internal headers, which turned it into globals. The rule for any
future split is therefore:

> **Anything that stops being `static` takes its family prefix in the same
> change.** Never let a split introduce a bare global.

## The scheme

| Scope | Prefix | Examples |
|---|---|---|
| Public API (exported) | `SDL_*`, `SDLop_*` | `SDL_CreateWindow`, `SDLop_PollRawEvents` |
| Core internals shared across core TUs | `SDLOP_*` | `SDLOP_keymap`, `SDLOP_dispatch_watchers`, `SDLOP_slot_at` |
| evdev raw input | `sdlop_evdev_*` | `sdlop_evdev_raw`, `sdlop_evdev_chord`, `sdlop_evdev_test_bit` |
| X11 driver | `sdlop_x11`, `x11_*`, `x11_glx_*`, `sdlop_xlib_*` | `sdlop_x11`, `x11_set_property`, `x11_glx_init`, `sdlop_xlib_display` |
| Wayland driver | `wayland_*` | `wayland_data`, `wayland_keyboard_listener`, `wayland_window_commit` |
| KMSDRM driver | `sdlop_kmsdrm`, `kmsdrm_*` | `sdlop_kmsdrm`, `kmsdrm_vid()`, `kmsdrm_swap_interval` |
| fbdev driver | `sdlop_fbdev`, `fbdev_*` | `sdlop_fbdev`, `fbdev_vt_rel_pending` |
| Windows driver | `win32_*` | `win32_window_proc`, `win32_taskbar_button_created` |
| GL / Vulkan offload | `sdlop_gl_offload`, `sdlop_vk_offload`, `SDLOP_*` | `sdlop_gl_offload`, `sdlop_vk_offload_extensions`, `SDLOP_find_device` |

The per-driver singleton keeps the driver's own name (`sdlop_x11`,
`sdlop_kmsdrm`, `sdlop_fbdev`, `wayland_data`); helpers hang off the family
prefix. Long-standing names that predate the splits and were never bare
(`sdlop`, the master state) are left alone.

## What is *not* renamed

- **Struct/union field names and type names.** They live in their own
  namespaces; renaming them only creates declaration/use mismatches.
- **String literals and `#include` paths.** Error messages, sonames
  (`"libxkbcommon-x11.so.0"`) and header names are data, not symbols.
- **Symbols owned by other libraries**, including the dynamically loaded
  ones reached through function pointers (`X11_*`, `SDLOP_WL_*`,
  `SDLOP_XKB_*`, libxcb's `xcb_*_id`). Renaming our pointers is fine;
  renaming the library's names is a bug.
- **Same-named locals, parameters and per-file `static`s.** They are not
  globals; a rename pass must leave them alone.

## Generated Wayland protocol interfaces

`wayland-scanner` emits one global per protocol interface
(`wl_surface_interface`, `xdg_wm_base_interface`, `zwp_tablet_v2_interface`,
…) into `sdlop_wayland_protos.c`. Those names are also exported by
`libwayland-client` itself, so they are renamed by a different mechanism —
not a token pass over generated code, but the `#define` shim in
`src/video/wayland/sdlop_wayland_dyn.h`:

```c
#define wl_surface_interface SDLOP_WL_wl_surface_interface_obj
```

`sdlop_wayland_dyn.h` must be included before any generated
`*-client-protocol.h` (every Wayland TU already does), which makes the
declarations in the generated headers, the definitions in the generated
code, and every `&wl_*_interface` reference expand to the `SDLOP_WL_*_obj`
names consistently — 76 interfaces today, zero bare ones. When adding a
protocol, add its interfaces to that block in the same change.

The server-side protocol code used by the tests (mini compositor) is
deliberately **not** renamed: it does not ship in the library.

## Checking a change

After any split or rename, against a build of the pre-change base:

```sh
nm -g --defined-only libsdlop.a   # no new names outside the prefixes above
nm -D --defined-only libSDLop.so  # exports unchanged (799 today)
```

A rename-only change must also satisfy: insertions == deletions per file,
and reverse-applying the rename map to the new tree reproduces the old tree
byte-for-byte outside comments. If a "rename" fails that test, it was not a
rename.
