#!/bin/sh
# SDLop - OHOS branch link-completeness check (no NDK required).
#
# Compiles every file in CMakeLists.txt's if(OHOS) source list to a host
# object and diffs undefined against defined symbols: anything SDLOP_*/
# SDL_* left undefined has no provider inside the branch and would fail a
# real link. This is how the missing D-Bus stub and gamepad mapping were
# found - the -fsyntax-only gate cannot see them. What remains undefined
# by design: OH_* platform APIs (ace_napi, ace_ndk, native_window, ...),
# napi_*, EGL/Vulkan entry points resolved through the dlopen loaders,
# and libc/libm/pthread. Verifying those names against the real NDK
# sysroot is the cross-build's job (docs/harmonyos-status.md); this
# check proves the branch is internally complete on any host, and its
# second half partial-links (ld -r) every object together, which catches
# duplicate external definitions - e.g. a platform header's file-scope
# consts (audit finding B7) - that nm diffing cannot see.
#
# Usage: tests/run_ohos_symbol_check.sh [CC]
set -eu

CC="${1:-${CC:-cc}}"
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
INC=$(sh "$ROOT/tools/fetch_ohos_headers.sh" --quiet) || {
    echo "ohos symbol check: no OpenHarmony headers available (see the message above)" >&2
    exit 1
}
command -v nm >/dev/null 2>&1 || {
    echo "ohos symbol check: nm is required but not on PATH" >&2
    exit 1
}
command -v ld >/dev/null 2>&1 || {
    echo "ohos symbol check: ld is required but not on PATH" >&2
    exit 1
}

# The branch's own list, so this check cannot drift from what CMake builds.
LIST=$(sed -n '/set(SDLop_OHOS_SOURCES/,/^  )/p' "$ROOT/CMakeLists.txt" \
       | grep -oE 'src/[^[:space:]]+\.c' | LC_ALL=C sort -u)
[ -n "$LIST" ] || {
    echo "ohos symbol check: could not extract SDLop_OHOS_SOURCES from CMakeLists.txt" >&2
    exit 1
}

TMP=$(mktemp -d "${TMPDIR:-/tmp}/sdlop-ohos-symbols.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0
count=0
for f in $LIST; do
    count=$((count + 1))
    obj="$TMP/$(printf '%s' "$f" | tr '/' '_').o"
    # The if(OHOS) branch's defines, plus the lock-cursor probe result the
    # compile gate forces on (so that branch is symbol-checked too).
    if ! "$CC" -c -std=gnu17 -D_GNU_SOURCE -D__OHOS__ -DEGL_NO_X11 \
             -DSDLop_VIDEO_OHOS=1 -DSDLOP_OHOS_HAVE_LOCK_CURSOR \
             -DSDLOP_HAVE_MEMFD_CREATE=0 -DSDLOP_HAVE_SHM_OPEN=0 -DSDLOP_HAVE_ICONV=0 \
             -I"$ROOT/include" -I"$ROOT/src" -isystem "$INC" \
             "$ROOT/$f" -o "$obj" 2>"$TMP/err"; then
        echo "FAILED to compile: $f"
        sed 's/^/    /' "$TMP/err"
        fail=1
    fi
done
[ "$fail" -eq 0 ] || exit 1

# Partial-link every object together: catches duplicate external definitions
# (e.g. a platform header's file-scope consts, audit finding B7) that the nm
# diff below cannot see. ld -r needs no undefined-symbol resolution, so the
# by-design-external OH_*/libc references do not matter here.
if ! ld -r "$TMP"/*.o -o "$TMP/all.o" 2>"$TMP/ld-err"; then
    echo "ohos symbol check: conflicting/duplicate definitions across branch objects (the link would fail):"
    sed 's/^/    /' "$TMP/ld-err"
    exit 1
fi

nm -u "$TMP"/*.o | sed -n 's/^ *U //p' | LC_ALL=C sort -u > "$TMP/undef"
nm --defined-only "$TMP"/*.o | awk '$2 ~ /^[TtDdBbRrWwVv]$/ {print $3}' | LC_ALL=C sort -u > "$TMP/defined"
comm -23 "$TMP/undef" "$TMP/defined" | grep -E '^SDLOP_|^SDL_' > "$TMP/unresolved" || true

if [ -s "$TMP/unresolved" ]; then
    echo "ohos symbol check: symbols with no provider in the branch (the link would fail):"
    sed 's/^/    /' "$TMP/unresolved"
    exit 1
fi
echo "ohos symbol check: all $count branch files are internally link-complete (SDLOP_*/SDL_* undefined-minus-defined is empty) and partial-link cleanly"
