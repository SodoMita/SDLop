#!/bin/sh
# SDLop - resolve the HarmonyOS/OpenHarmony public C headers for syntax checks.
#
# Usage: fetch_ohos_headers.sh [--quiet]     -> prints the include directory
#
# tests/run_ohos_compile_check.sh type-checks src/video/ohos and src/core/ohos
# against the platform's own headers. Those headers are NOT in this repository:
# the full set is ~2.3 MB of text, and the official OHOS NDK that ships them is a
# ~2 GB download (docs/harmonyos-research.md section 2). Fetching them here keeps
# the check runnable anywhere while the tree stays free of vendored platform
# headers.
#
# Sources, in priority order - the first one that answers wins:
#   1. $SDLOP_OHOS_HEADERS                       (explicit override)
#   2. an installed SDK/NDK sysroot              ($OHOS_SDK_NATIVE, $OHOS_NDK_HOME,
#      $OHOS_SDK, $OHOS_BASE_SDK_HOME/<ver>/native/sysroot, ~/ohos-sdk, ...) - the
#      real thing, so this is also what a cross-build machine gets
#   3. external/ohos-headers from a previous run (offline reuse)
#   4. openharmony/interface_sdk_c (master) + KhronosGroup/EGL-Registry, downloaded
#      from GitHub and expanded into external/ohos-headers
#
# interface_sdk_c is ISC/BSD-3-clause ("Copyright (c) 2023 Huawei Device Co.,
# Ltd."); EGL-Registry carries the Khronos permission notice. Both permit
# redistribution; neither is redistributed here - the download is a local build
# cache, which is why external/ohos-headers is in .gitignore.
#
# The SDK's repository layout differs from the include paths its own headers use
# (arkui/ace_engine/native/native_type.h is included as <arkui/native_type.h>), so
# step 4 cannot just unpack a directory: it resolves the include closure by
# compiling a probe translation unit and copying whichever file the compiler asked
# for. Self-healing that loop is shorter than any manifest that would go stale.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUT="$ROOT/external/ohos-headers"
CACHE="${SDLOP_OHOS_SDK_CACHE:-${TMPDIR:-/tmp}/sdlop-ohos-sdk}"
QUIET=${1:-}

say() { [ "$QUIET" = "--quiet" ] || printf '%s\n' "$*" >&2; }

# ---------------------------------------------------------------- probe ----

# Exactly what src/video/ohos and src/core/ohos include. Transitive includes are
# resolved by the loop below, not listed here.
PROBE_C="#include <ace/xcomponent/native_interface_xcomponent.h>
#include <ace/xcomponent/native_xcomponent_key_event.h>
#include <arkui/native/ui_input_event.h>
#include <native_window/external_window.h>
#include <native_buffer/native_buffer.h>
#include <napi/native_api.h>
#include <window_manager/oh_display_manager.h>
#include <window_manager/oh_window.h>
#include <database/pasteboard/oh_pasteboard.h>
#include <database/udmf/udmf.h>
#include <database/udmf/uds.h>
#include <deviceinfo.h>
#include <rawfile/raw_file_manager.h>
#if defined(__has_include)
#  if __has_include(<EGL/egl.h>)
#    include <EGL/egl.h>
#    include <EGL/eglext.h>
#  endif
#endif
int main(void) { return 0; }
"

CC_BIN="${CC:-${CC_FOR_BUILD:-cc}}"

probe_missing() {
    # $1 = include dir to test. Prints the first missing include path, if any.
    tmp=$(mktemp "${TMPDIR:-/tmp}/sdlop-ohos-probe.XXXXXX.c")
    printf '%s' "$PROBE_C" > "$tmp"
    out=$("$CC_BIN" -fsyntax-only -std=gnu17 -D_GNU_SOURCE -D__OHOS__ -DEGL_NO_X11 \
               -I"$1" "$tmp" 2>&1 || true)
    rm -f "$tmp"
    # Not anchored: gcc prefixes the diagnostic with <file>:<line>:<col>:
    printf '%s' "$out" | grep -oE 'fatal error: [A-Za-z0-9_./-]+: No such file' | head -1 | sed 's/^fatal error: //; s/: No such file$//'
}

probe_ok() {
    [ -z "$(probe_missing "$1")" ]
}

# ------------------------------------------------------- existing installs ----

from_environment() {
    for cand in \
        "${SDLOP_OHOS_HEADERS:-}" \
        "${OHOS_SDK_NATIVE:-}/usr/include" \
        "${OHOS_NDK_HOME:-}/usr/include" \
        "${OHOS_NDK_HOME:-}/sysroot/usr/include" \
        "${OHOS_SDK:-}/native/sysroot/usr/include" \
        "$HOME"/ohos-sdk/*/native/sysroot/usr/include \
        "$HOME"/command-line-tools/sdk/*/native/sysroot/usr/include \
        "${OHOS_BASE_SDK_HOME:-}"/*/native/sysroot/usr/include \
        /opt/ohos-sdk/*/native/sysroot/usr/include; do
        [ -n "$cand" ] || continue
        if [ -f "$cand/ace/xcomponent/native_interface_xcomponent.h" ] && probe_ok "$cand"; then
            say "using installed OHOS headers: $cand"
            printf '%s\n' "$cand"
            exit 0
        fi
    done
    return 0
}

from_previous_run() {
    if [ -f "$OUT/ace/xcomponent/native_interface_xcomponent.h" ] && probe_ok "$OUT"; then
        say "using previously fetched headers: $OUT"
        printf '%s\n' "$OUT"
        exit 0
    fi
}

# ---------------------------------------------------------------- download ----

fetch() {
    # fetch <url> <dest>
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --max-time 300 "$1" -o "$2"
    elif command -v wget >/dev/null 2>&1; then
        wget -q -O "$2" "$1"
    elif command -v python3 >/dev/null 2>&1; then
        python3 -c 'import sys,urllib.request; urllib.request.urlretrieve(sys.argv[1], sys.argv[2])' "$1" "$2"
    else
        echo "fetch_ohos_headers: need curl, wget or python3 to download the SDK" >&2
        return 1
    fi
}

api_raw() {
    # api_raw <repo> <path> <dest>   (api.github.com raw media type, unauthenticated)
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --max-time 120 -H 'Accept: application/vnd.github.raw+json' \
            "https://api.github.com/repos/$1/contents/$2?ref=$3" -o "$4"
    elif command -v gh >/dev/null 2>&1; then
        gh api -H 'Accept: application/vnd.github.raw+json' "repos/$1/contents/$2?ref=$3" > "$4"
    else
        return 1
    fi
}

materialize() {
    mkdir -p "$CACHE" "$OUT"

    src_root="$CACHE/interface_sdk_c-master"
    if [ ! -d "$src_root" ]; then
        say "downloading openharmony/interface_sdk_c (master, ~3.7 MB)..."
        tgz="$CACHE/interface_sdk_c.tgz"
        fetch "https://codeload.github.com/openharmony/interface_sdk_c/tar.gz/refs/heads/master" "$tgz" || {
            rm -f "$tgz"
            return 1
        }
        mkdir -p "$CACHE/unpack"
        tar xzf "$tgz" -C "$CACHE/unpack" || return 1
        mv "$CACHE/unpack/interface_sdk_c-master" "$src_root"
        rm -rf "$CACHE/unpack" "$tgz"
    fi

    # EGL types: only when the host has none. sdlop_egl_dyn.h needs the *types* to
    # compile the GL backend even though libEGL is dlopen-ed at run time.
    if [ ! -f "$OUT/EGL/egl.h" ]; then
        sys_egl=$(printf '#include <EGL/egl.h>\n' | "$CC_BIN" -E -x c - >/dev/null 2>&1 && echo yes || echo no)
        if [ "$sys_egl" = yes ]; then
            say "using the system EGL headers"
        else
            say "no system EGL headers; fetching Khronos EGL-Registry/api..."
            mkdir -p "$OUT/EGL" "$OUT/KHR"
            for f in EGL/egl.h EGL/eglext.h EGL/eglplatform.h KHR/khrplatform.h; do
                api_raw KhronosGroup/EGL-Registry "api/$f" main "$OUT/$f" || rm -f "$OUT/$f"
            done
        fi
    fi

    # Resolve the include closure: ask the compiler what is missing, find that
    # filename in the SDK tree, install it at the path the compiler wanted.
    i=0
    while [ "$i" -lt 300 ]; do
        i=$((i + 1))
        miss=$(probe_missing "$OUT")
        [ -n "$miss" ] || { say "include closure resolved ($i probes)"; return 0; }
        base=$(basename "$miss")
        found=$(find "$src_root" -name "$base" \
                    -not -path '*/zh-cn/*' -not -path '*/en-US/*' \
                    -not -path '*/test/*' -not -path '*/tests/*' 2>/dev/null | head -1)
        if [ -z "$found" ]; then
            echo "fetch_ohos_headers: '$miss' is not in interface_sdk_c; cannot continue" >&2
            return 1
        fi
        mkdir -p "$OUT/$(dirname "$miss")"
        cp "$found" "$OUT/$miss"
    done
    echo "fetch_ohos_headers: include closure did not converge" >&2
    return 1
}

# ------------------------------------------------------------------ main ----

[ -n "${SDLOP_OHOS_HEADERS:-}" ] && from_environment
from_environment
from_previous_run
materialize || {
    cat >&2 <<EOF
fetch_ohos_headers: could not obtain the OpenHarmony headers.

This only blocks the OHOS syntax check, never a normal build. Options:
  - install the OHOS NDK and point at it:
      SDLOP_OHOS_HEADERS=\$OHOS_SDK_NATIVE/usr/include tests/run_ohos_compile_check.sh
  - or allow the download from codeload.github.com / api.github.com and re-run.
EOF
    exit 1
}
probe_ok "$OUT" || { echo "fetch_ohos_headers: headers at $OUT do not compile the probe" >&2; exit 1; }
printf '%s\n' "$OUT"
