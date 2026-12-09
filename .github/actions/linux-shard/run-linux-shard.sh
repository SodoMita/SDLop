#!/usr/bin/env bash
# Run one shard of the Linux test suite against the display server that shard
# actually needs.
#
# Why shards and not plain -j: the suite is 111 tests, but 22 of the 28 X11
# tests are RUN_SERIAL because they inject pointer/keyboard input or own the
# EWMH state of the desktop. On one display ctest -j must run those one at a
# time, which is why the sandbox's own test step measured 37 s of wall clock for
# 63.6 s of test time. Three shards with three separate servers overlap instead.
#
# The split is by protocol, not by count, because that is where the cost is and
# because it is what the tests need:
#
#   x11     28 tests,  27.3 s  -> its own Xvfb (and openbox when the row asks
#                                for a window manager), nothing else running on
#                                it, so input injection and focus are stable
#   wayland 31 tests,  26.9 s  -> its own weston; no X server at all, so a
#                                test that unexpectedly falls back to X11 fails
#                                instead of quietly passing on the wrong driver
#   other   52 tests,   9.4 s  -> no server needed: export/layout/ABI gates,
#                                fbdev, kmsdrm, dummy-driver tests
#
# Usage: run-linux-shard.sh <x11|wayland|other> [wm]
#   wm defaults to none; pass "openbox" for the row that exercises EWMH.
set -uo pipefail

SHARD="${1:?usage: run-linux-shard.sh <x11|wayland|other> [wm]}"
WM="${2:-none}"

BUILD_DIR="${SDLOP_BUILD_DIR:-build}"
XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/xdg}"
export XDG_RUNTIME_DIR
export LIBGL_ALWAYS_SOFTWARE="${LIBGL_ALWAYS_SOFTWARE:-1}"
export SDLOP_TEST_STRICT="${SDLOP_TEST_STRICT:-1}"
mkdir -p -m 700 "$XDG_RUNTIME_DIR"

case "$SHARD" in
  x11)
    TESTS="test_glx test_window_api_x11 test_x11 test_x11_barriers
           test_x11_barriers_nomodule test_x11_clipboard
           test_x11_clipboard_noxfixes test_x11_dnd test_x11_hittest
           test_x11_icc test_x11_layout test_x11_minimal test_x11_modes
           test_x11_noshm test_x11_pen test_x11_pen_off test_x11_raw_source
           test_x11_shape test_x11_shape_nomodule test_x11_sync
           test_x11_sync_nomodule test_x11_touch test_x11_transparent
           test_x11_transparent_noshm test_x11_xim test_x11_xim_composition
           test_x11_xsettings test_x11_xsettings_off"
    # A display number unique to this row and shard: rows of the same workflow
    # run on separate runners, but a local run of two shards side by side must
    # not collide either.
    DISPLAY_NUM="${SDLOP_DISPLAY_NUM:-99}"
    Xvfb ":$DISPLAY_NUM" -screen 0 1280x1024x24 -nolisten tcp \
          +extension RANDR +extension MIT-SHM &
    export DISPLAY=":$DISPLAY_NUM"
    for _ in $(seq 100); do [ -S "/tmp/.X11-unix/X$DISPLAY_NUM" ] && break; sleep 0.1; done
    [ -S "/tmp/.X11-unix/X$DISPLAY_NUM" ] || { echo "::error::Xvfb did not start"; exit 1; }
    if [ "$WM" = openbox ]; then
      # Without a window manager there is no _NET_WM_STATE, no focus stealing
      # prevention and no _NET_ACTIVE_WINDOW: the EWMH paths silently take
      # their fallback branches and the openbox row would test nothing.
      openbox --sm-disable &
      sleep 2
    fi
    ;;
  wayland)
    TESTS="test_wayland test_wayland_buffers test_wayland_buffers_viewporter
           test_wayland_clipboard test_wayland_cursor_noshape
           test_wayland_cursor_shape test_wayland_cursor_theme
           test_wayland_dnd_bigtext test_wayland_dnd_disabled
           test_wayland_dnd_files test_wayland_dnd_refuse test_wayland_dnd_text
           test_wayland_hidpi_buffer test_wayland_hidpi_fractional
           test_wayland_hidpi_lowdpi test_wayland_hidpi_noviewport
           test_wayland_hidpi_output test_wayland_pen_off test_wayland_pen_on
           test_wayland_pinch_off test_wayland_pinch_v1 test_wayland_pinch_v3
           test_wayland_resize test_wayland_textinput test_wayland_toplevel_all
           test_wayland_toplevel_none test_wayland_warp_hint test_wayland_warp_warp
           test_wayland_wheel_v4 test_wayland_wheel_v7 test_wayland_wheel_v9"
    SOCKET="${SDLOP_WAYLAND_SOCKET:-ci-wayland}"
    # headless backend: renders with pixman, no GPU, no X.
    weston --backend=headless-backend.so --socket="$SOCKET" \
           --width=1280 --height=720 --idle-time=0 &
    export WAYLAND_DISPLAY="$SOCKET"
    for _ in $(seq 200); do [ -S "$XDG_RUNTIME_DIR/$SOCKET" ] && break; sleep 0.1; done
    [ -S "$XDG_RUNTIME_DIR/$SOCKET" ] || { echo "::error::weston did not start"; exit 1; }
    ;;
  other)
    # No hard-coded list here: "everything that is not X11 or Wayland" is
    # computed from ctest's own registry below. A new portable test therefore
    # lands in this shard automatically instead of running in no shard at all -
    # which is what a static list quietly does.
    # Deliberately no X server and no weston here: these tests must not need
    # one. If one of them starts requiring a display, that is a regression this
    # shard is well placed to catch.
    ;;
  *)
    echo "unknown shard: $SHARD" >&2
    exit 2
    ;;
esac

cd "$BUILD_DIR" || exit 1

# The X11 and Wayland lists above are explicit on purpose: they are the tests
# that need a particular server, and a rename should be seen in the diff. The
# rest is derived, so nothing can fall between the shards.
if [ "$SHARD" = other ]; then
  REGISTRY="/tmp/ctest-$SHARD.json"
  ctest --show-only=json-v1 > "$REGISTRY"
  TESTS=$(python3 - "$REGISTRY" <<'PYEOF'
import json, re, sys
names = sorted(t['name'] for t in json.load(open(sys.argv[1]))['tests'])
keep = [n for n in names
        if not re.match(r'^(test_x11|test_window_api_x11|test_glx)', n)
        and not n.startswith('test_wayland')]
print(' '.join(keep))
PYEOF
)
fi

# Both directions, like the Windows shards: a name the build does not have must
# fail loudly (a typo would silently drop a test), and the shard's own count is
# printed so a shrinking suite is visible in the log.
REGISTRY="/tmp/ctest-$SHARD.json"
ctest --show-only=json-v1 > "$REGISTRY"
python3 - "$TESTS" "$SHARD" "$REGISTRY" <<'PYEOF'
import json, sys
names = {t['name'] for t in json.load(open(sys.argv[3]))['tests']}
mine = set(sys.argv[1].split())
unknown = sorted(mine - names)
if unknown:
    print(f"::error::{sys.argv[2]} shard lists tests this build does not have: {unknown}")
    sys.exit(1)
print(f"{sys.argv[2]}: {len(mine)} tests (build has {len(names)})")
PYEOF
[ $? -eq 0 ] || exit 1

ctest --output-on-failure --timeout 120 -j"$(nproc)" \
      -R "^($(echo $TESTS | tr ' ' '|'))$"
