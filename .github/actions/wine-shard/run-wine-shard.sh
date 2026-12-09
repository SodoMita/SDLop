#!/usr/bin/env bash
# Run one shard of the Wine test suite on its own X display and its own Wine
# prefix.
#
# Why this exists (the long version is in ci.yml): ctest -j cannot parallelise
# this suite. 36 of the 42 tests are RUN_SERIAL because they inject input or own
# global OS state, and they are RUN_SERIAL for a real reason - two of them on
# one desktop and the injected keys land in the other window, so every event
# count reads 0. Sum of test times is 197 s and the wall clock with -j is ~175 s.
#
# Separate displays and prefixes remove the shared desktop, so separate shards
# do overlap.
#
# Sets:
#   TEST_SET     required: name of the set (see below)
#   SHARD_DIR    build directory, default "build"
#   DISPLAY_NUM  X display number, default 99
#   WM           "openbox" to run a window manager, anything else for none
#
# The sets are balanced by measured time from run 48312445482's windows Release
# row (197.3 s total across 42 tests, greedy longest-first -> 66/66/66). Two
# constraints are not negotiable and are why the sets are not a plain slice:
#   * test_win32_gl and test_win32_vulkan go together, gl first: winevulkan
#     initialises on the back of a live GL context in the prefix. Split across
#     shards, vulkan dies with "Subprocess killed" with no output from the test.
#     Both are in set `a` here; the `windows` job has no test_win32_vulkan in
#     its build at all, so its own sets name only what that build produces.
#   * everything ending in _shared needs SDLop.dll next to the executables.
set -uo pipefail

SET="${1:?usage: run-wine-shard.sh <set-name>}"
SHARD_DIR="${SHARD_DIR:-build}"
DISPLAY_NUM="${DISPLAY_NUM:-99}"
WM="${WM:-none}"

case "$SET" in
  a)
    TESTS="test_win32_gl test_win32_gl_shared
           test_win32_raw_keyboard_once test_win32_attention_shared
           test_win32_raw_mouse_e2e_shared test_win32_clipboard
           test_win32_raw_keyboard_e2e_shared test_win32_close
           test_win32_cursor test_win32_raw_keyboard test_win32_windowsize
           test_win32_fileops_shared api_exports_check options_check"
    ;;
  b)
    TESTS="test_win32_windowmgmt test_quick_suite test_win32_attention
           test_main_callbacks_shared test_win32_raw_input_events
           test_win32_raw_keyboard_e2e test_win32_dnd_exposed_shared
           test_win32_cursor_shared test_win32_hittest_shared test_win32_icc
           test_win32_shape_shared test_win32_fileops test_win32_keycodes
           test_hidraw_ps"
    ;;
  c)
    TESTS="test_win32_windowmgmt_shared test_core_shared
           test_win32_raw_coexist test_main_callbacks test_win32_raw_mouse_e2e
           test_win32_clipboard_shared test_win32_dnd_exposed
           test_win32_close_shared test_win32_hittest test_core
           test_win32_shape test_win32_windowsize_shared
           test_win32_raw_input test_win32_scancodes"
    ;;
  *)
    echo "unknown test set: $SET" >&2
    exit 2
    ;;
esac

export WINEDEBUG="${WINEDEBUG:--all}"
export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-mscoree,mshtml=}"
export WINEESYNC="${WINEESYNC:-1}"
export WINEFSYNC="${WINEFSYNC:-1}"

# One prefix per shard: a shared one serialises on the server and, worse, a
# test that leaves the desktop owned by a hung process poisons the others.
export WINEPREFIX="${WINEPREFIX:-$RUNNER_TEMP/wineprefix-$SET}"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-$RUNNER_TEMP/xdgrt-$SET}"
mkdir -p -m 700 "$XDG_RUNTIME_DIR"

# wine64's own directory is not on PATH on ubuntu-24.04 and there is no `wine`
# wrapper; the mingw toolchain file resolves wine at configure time, so the
# binary has to resolve here too.
for d in /usr/lib/wine /usr/lib/x86_64-linux-gnu/wine /usr/libexec/wine; do
  [ -d "$d" ] && export PATH="$d:$PATH"
done
command -v wine64 >/dev/null || { echo "::error::no wine64 on PATH"; exit 1; }

# Display first: booting a prefix with no display is the case Wine is slowest
# at, and it used to cost 232 s here (see ci.yml).
Xvfb ":$DISPLAY_NUM" -screen 0 1280x1024x24 -nolisten tcp &
export DISPLAY=":$DISPLAY_NUM"
for _ in $(seq 100); do [ -S "/tmp/.X11-unix/X$DISPLAY_NUM" ] && break; sleep 0.1; done
[ -S "/tmp/.X11-unix/X$DISPLAY_NUM" ] || { echo "::error::Xvfb did not start"; exit 1; }

if [ "$WM" = openbox ]; then
  openbox --sm-disable &
  sleep 2
fi

# wineboot is not in ubuntu-24.04's wine64 package (it ships wine64 and
# wineserver only; wineboot comes from the `wine` metapackage, which drags in
# the wine32 path that hangs a non-interactive install). `wine64 wineboot -i`
# runs the same tool as a PE builtin; verified to produce an identical prefix.
WINEBOOT="$(command -v wineboot || true)"
if [ -z "$WINEBOOT" ]; then
  WINEBOOT="$( [ -x /usr/lib/wine/wine64 ] && echo /usr/lib/wine/wine64 || command -v wine64 ) wineboot"
fi
# shellcheck disable=SC2086
s=$(date +%s)
$WINEBOOT -i || true
echo "wineboot took $(( $(date +%s) - s ))s (set $SET)"

# The PE loader looks in the executable's own directory first, so the DLL and
# its MinGW runtime have to sit beside the tests or every *_shared test fails
# with a loader error.
cp -v "$SHARD_DIR/libSDLop.dll" "$SHARD_DIR/" 2>/dev/null || true
for dll in "$(x86_64-w64-mingw32-gcc -print-file-name=libgcc_s_seh-1.dll)" \
           /usr/x86_64-w64-mingw32/lib/libwinpthread-1.dll \
           /usr/lib/gcc/x86_64-w64-mingw32/*/libwinpthread-1.dll; do
  [ -f "$dll" ] && cp -v "$dll" "$SHARD_DIR/" || true
done
export PATH="$PWD/$SHARD_DIR:$PATH"

# If configure did not pick up wine, ctest execs the .exe directly and every
# test reports a failure that has nothing to do with the code.
if ! grep -q wine "$SHARD_DIR/CTestTestfile.cmake"; then
  echo "::error title=no wine emulator::CTestTestfile.cmake has no wine command"
  exit 1
fi

cd "$SHARD_DIR" || exit 1

# Both directions: a name the build does not have fails the shard (a typo must
# not silently drop a test), and the count is printed so a shrinking suite is
# visible in the log rather than in a later audit.
REGISTRY="/tmp/ctest-wine-$SET.json"
ctest --show-only=json-v1 > "$REGISTRY"
python3 - "$TESTS" "$SET" "$REGISTRY" <<'PYEOF'
import json, sys
names = {t['name'] for t in json.load(open(sys.argv[3]))['tests']}
mine = set(sys.argv[1].split())
unknown = sorted(mine - names)
if unknown:
    print(f"::error::set {sys.argv[2]} lists tests this build does not have: {unknown}")
    sys.exit(1)
print(f"set {sys.argv[2]}: {len(mine)} tests (build has {len(names)})")
PYEOF
[ $? -eq 0 ] || exit 1

# Not serial: RUN_SERIAL keeps the input-injecting tests exclusive.
ctest --output-on-failure --timeout 180 -j"$(nproc)" \
      -R "^($(echo $TESTS | tr ' ' '|'))$"
