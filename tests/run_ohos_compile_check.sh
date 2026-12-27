#!/bin/sh
# SDLop - HarmonyOS / OpenHarmony compile gate (host syntax check).
#
# There is no OHOS cross-compiler in this sandbox or in the free CI runners, and
# the NDK is a ~2 GB download (docs/harmonyos-research.md section 2), so what can
# be checked here is that every OHOS source file *compiles to an object* against
# the platform's own public headers. tools/fetch_ohos_headers.sh locates them:
# an installed SDK/NDK sysroot if there is one, otherwise a download of the public
# header repository into external/ohos-headers (gitignored - it is a build
# cache, not something this tree carries).
#
# What this catches: wrong enumerator spelling (the OH KeyCode enum and the UDMF
# record getters are full of these), wrong function signatures, missing
# declarations, the bool-vs-pointer return mistakes that a void *GL_CreateContext
# invites. Compiling (not -fsyntax-only) also catches dead code in the OHOS
# files - the -Werror tier below exists because syntax-only hid an unused
# helper for one PR cycle. What it cannot catch: link errors (the real NDK
# sysroot decides; tests/run_ohos_symbol_check.sh covers internal
# completeness),
# ABI behaviour, and anything that only shows up on a device.
#
# A real cross-build is `cmake -B build-ohos -DCMAKE_TOOLCHAIN_FILE=...` with the
# SDK's toolchain file; that is the CI job described in docs/harmonyos-status.md.
#
# Usage: tests/run_ohos_compile_check.sh [CC]
set -eu

CC="${1:-${CC:-cc}}"
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
INC=$(sh "$ROOT/tools/fetch_ohos_headers.sh" --quiet) || {
    echo "ohos compile gate: no OpenHarmony headers available (see the message above)" >&2
    exit 1
}
echo "headers: $INC"

SRC="
src/video/ohos/sdlop_ohos.c
src/video/ohos/sdlop_ohos_window.c
src/video/ohos/sdlop_ohos_vulkan.c
src/video/ohos/sdlop_ohos_opengl.c
src/video/ohos/sdlop_ohos_clipboard.c
src/core/ohos/sdlop_ohos_napi.c
src/internal/sdlop_rawinput_stub_ohos.c
"

# The core files whose behaviour changes under the OHOS platform defines: they
# must still compile with evdev switched off (SDLOP_HAVE_EVDEV=0) and with the
# raw-input entry points coming from the stub instead of sdlop_evdev.c. The
# defines below are what the if(OHOS) branch of CMakeLists.txt passes.
# The group after SDL_joystick_dummy_backend.c calls into the D-Bus stub
# and the gamepad mapping tables: the gate is syntax-only and cannot see
# undefined symbols, but it can at least keep those files compiling under
# the OHOS defines (tests/run_ohos_symbol_check.sh covers the link itself).
CORE="
src/SDLop_core.c
src/SDL_video.c
src/SDL_keyboard.c
src/SDL_thread.c
src/SDL_timer.c
src/SDL_qsort.c
src/SDL_atomic.c
src/SDL_mutex.c
src/SDL_surface.c
src/SDL_main.c
src/SDL_power.c
src/SDL_joystick_dummy_backend.c
src/SDL_gamepad.c
src/SDL_gamepad_mapping.c
src/SDL_desktop.c
src/SDL_dialog.c
src/SDL_ime_dbus.c
src/internal/sdlop_dbus_stub_android.c
src/SDL_gl.c
src/SDL_vulkan.c
src/sensor/SDL_sensor.c
src/video/sdlop_egl_dyn.c
src/video/sdlop_gl_offload.c
"

# -DEGL_NO_X11: the Khronos eglplatform.h otherwise wants X11 headers, which
# this platform does not have either. -DSDLOP_OHOS_HAVE_LOCK_CURSOR exercises
# the API-22 relative-mouse branch too, so it cannot rot into uncompiled code.
# No SDLOP_HAVE_* defines are passed: like the Android branch, the OHOS branch
# of CMake leaves sdlop_portable.h's fallback block in charge, so this checks
# that path. The platform headers are -isystem: warnings inside them (unused
# DNG properties in image_common.h and friends) are not ours to fix; errors
check() {
    # $1 = file, $2 = extra flags. Prints warnings even on success (they do
    # not fail CORE files), but never hides them.
    if out=$("$CC" -c -std=gnu17 -Wall -Wextra -Wno-unused-parameter $2 \
                 -D_GNU_SOURCE -D__OHOS__ -DSDLOP_OHOS_HAVE_LOCK_CURSOR -DEGL_NO_X11 \
                 -DSDLop_VIDEO_OHOS=1 \
                 -I"$ROOT/include" -I"$ROOT/src" -isystem "$INC" "$ROOT/$1" -o /dev/null 2>&1); then
        printf 'ok       %s\n' "$1"
        if [ -n "$out" ]; then printf '%s\n' "$out" | sed 's/^/         /'; fi
    else
        printf 'FAILED   %s\n' "$1"
        printf '%s\n' "$out" | sed 's/^/         /'
        fail=1
    fi
    return 0 # not the last test's status: callers loop under set -e
}

fail=0
# OHOS-owned files are -Werror-clean (dead helpers and unused statics are
# ours to fix); shared core files only fail on errors.
for f in $SRC; do check "$f" -Werror; done
for f in $CORE; do check "$f" ""; done

if [ "$fail" -eq 0 ]; then
    echo "ohos compile gate: all sources compile against the OHOS platform headers"
fi
exit "$fail"
