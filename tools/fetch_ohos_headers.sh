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
#   4. openharmony/interface_sdk_c + KhronosGroup/EGL-Registry at pinned
#      revisions (SDK_SHA / EGL_SHA below), downloaded from GitHub into
#      external/ohos-headers
#
# The revisions are pinned to commit SHAs, not branches: the gate's verdict must
# not depend on the day it ran. Bump the two SHAs deliberately, then re-run
# tests/run_ohos_compile_check.sh.
#
# interface_sdk_c is ISC/BSD-3-clause ("Copyright (c) 2023 Huawei Device Co.,
# Ltd."); EGL-Registry carries the Khronos permission notice. Both permit
# redistribution; neither is redistributed here - the download is a local build
# cache, which is why external/ohos-headers is in .gitignore.
#
# The SDK's repository layout differs from the include paths its own headers use
# (arkui/ace_engine/native/native_type.h is included as <arkui/native_type.h>), so
# step 4 cannot just unpack a directory: it resolves the include closure by
# compiling a probe translation unit and copying the file the compiler asked for.
# The copy is chosen by include path and by the including header's kit - never by
# basename alone (several kits ship an error_code.h, and find order is a
# filesystem accident, not a selection strategy) - and is accepted only when the
# probe compiles cleanly. A wrong-but-present header produces errors, not a
# missing-file diagnostic, and must fail loudly rather than be blessed.
# Self-healing that loop is shorter than any manifest that would go stale.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUT="$ROOT/external/ohos-headers"
CACHE="${SDLOP_OHOS_SDK_CACHE:-${TMPDIR:-/tmp}/sdlop-ohos-sdk}"
QUIET=${1:-}

# Pinned upstream revisions (see the header comment). interface_sdk_c: master
# at pinning time; EGL-Registry: main at pinning time.
SDK_SHA="584e2d9bfe1246abf182395ab69e4dd297f75c20"
EGL_SHA="aa39a34729e6d20b0b982e279c351976a5c91075"

say() { [ "$QUIET" = "--quiet" ] || printf '%s\n' "$*" >&2; }

# ---------------------------------------------------------------- probe ----

# Exactly what src/video/ohos and src/core/ohos include. Transitive includes are
# resolved by the loop below, not listed here. pixelmap_native.h comes before
# oh_window.h for the reason sdlop_ohos_window.c documents: oh_window.h's
# transitive includes use OH_PixelmapNative without declaring it, so the probe
# (like every TU that pulls oh_window.h) must declare it first.
PROBE_C="#include <ace/xcomponent/native_interface_xcomponent.h>
#include <ace/xcomponent/native_xcomponent_key_event.h>
#include <arkui/native/ui_input_event.h>
#include <native_window/external_window.h>
#include <native_buffer/native_buffer.h>
#include <napi/native_api.h>
#include <window_manager/oh_display_manager.h>
#include <multimedia/image_framework/image/pixelmap_native.h>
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

probe_compile() {
    # $1 = include dir. Diagnostics go to stdout; the return status is the
    # compiler's (0 = the probe TU compiled cleanly).
    tmp=$(mktemp "${TMPDIR:-/tmp}/sdlop-ohos-probe.XXXXXX.c")
    printf '%s' "$PROBE_C" > "$tmp"
    "$CC_BIN" -fsyntax-only -std=gnu17 -D_GNU_SOURCE -D__OHOS__ -DEGL_NO_X11 \
        -I"$1" "$tmp" 2>&1
    rc=$?
    rm -f "$tmp"
    return $rc
}

probe_missing() {
    # $1 = include dir. Prints "<missing-include>|<including-file>" for the
    # first missing header, or nothing when the failure (if any) is not a
    # missing file. The including file is how the closure loop tells apart
    # same-named headers from different kits: an arkui header that includes
    # <error_code.h> wants arkui's error_code.h, not filemanagement's.
    out=$(probe_compile "$1" || true)
    # gcc: "fatal error: foo.h: No such file or directory";
    # clang: "fatal error: 'foo.h' file not found". Both carry the
    # including file as "<file>:<line>:<col>:" in front.
    printf '%s' "$out" | grep -m1 'fatal error:' | sed -n \
        -e 's#^\([^:]*\):[0-9][0-9]*:[0-9][0-9]*: fatal error: \([A-Za-z0-9_./-]*\): No such file.*#\2|\1#p' \
        -e "s#^\([^:]*\):[0-9][0-9]*:[0-9][0-9]*: fatal error: '\([^']*\)' file not found.*#\2|\1#p"
}

probe_ok() {
    # Strict: the probe must compile, not merely miss nothing. A wrong
    # same-named header fails with hundreds of errors and no missing-file
    # diagnostic - the old test (no missing include = success) blessed that.
    probe_compile "$1" >/dev/null 2>&1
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
    # api_raw <repo> <path> <ref> <dest>   (contents API, raw media type)
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --max-time 120 -H 'Accept: application/vnd.github.raw+json' \
            "https://api.github.com/repos/$1/contents/$2?ref=$3" -o "$4"
    elif command -v gh >/dev/null 2>&1; then
        gh api -H 'Accept: application/vnd.github.raw+json' "repos/$1/contents/$2?ref=$3" > "$4"
    else
        return 1
    fi
}

find_candidate() {
    # $1 = missing include path, $2 = including file (the probe TU or a header
    # already installed under $OUT). Prints the interface_sdk_c file to install
    # there. Preference order:
    #   1. path ends with /<missing>          (exact kit-layout match)
    #   2. same top-level kit as the includer (arkui's error_code.h for an
    #      arkui header, not filemanagement's)
    #   3. top-level kit named by <missing>   (<arkui/...> -> arkui/)
    #   4. first in sorted order              (arbitrary, but deterministic)
    # Candidates are sorted before any of this, so filesystem order can never
    # influence the outcome.
    miss=$1
    first=$(printf '%s' "$miss" | cut -d/ -f1)
    kit=""
    case "$2" in
        "$OUT"/*)
            rel=${2#"$OUT"/}
            case "$rel" in
                */*) kit=$(printf '%s' "$rel" | cut -d/ -f1) ;;
            esac
            ;;
    esac
    find "$SRCROOT" -name "$(basename "$miss")" \
        -not -path '*/zh-cn/*' -not -path '*/en-US/*' \
        -not -path '*/test/*' -not -path '*/tests/*' 2>/dev/null \
        | LC_ALL=C sort > "$CACHE/candidates.txt"
    awk -v miss="$miss" -v kit="$kit" -v first="$first" '
        { if (tier4 == "") tier4 = $0 }
        { if (tier3 == "" && index($0, "/" first "/")) tier3 = $0 }
        { if (kit != "" && tier2 == "" && index($0, "/" kit "/")) tier2 = $0 }
        { if (tier1 == "" && substr($0, length($0) - length(miss)) == "/" miss) tier1 = $0 }
        END { print (tier1 != "" ? tier1 : tier2 != "" ? tier2 : tier3 != "" ? tier3 : tier4) }
    ' "$CACHE/candidates.txt"
}

materialize() {
    mkdir -p "$CACHE" "$OUT"

    # A previously fetched tree that fails the probe for a non-missing reason
    # contains wrong same-named headers (the failure this loop used to
    # bless). Discard it and rebuild from scratch rather than layering the
    # closure on top of the poisoned files.
    if ! probe_ok "$OUT"; then
        if [ -z "$(probe_missing "$OUT")" ]; then
            say "discarding stale fetched headers at $OUT (probe fails); rebuilding"
            rm -rf "$OUT"
            mkdir -p "$OUT"
        fi
    fi

    SRCROOT="$CACHE/interface_sdk_c-$SDK_SHA"
    if [ ! -d "$SRCROOT" ]; then
        say "downloading openharmony/interface_sdk_c @ $SDK_SHA (~3.7 MB)..."
        tgz="$CACHE/interface_sdk_c-$SDK_SHA.tgz"
        fetch "https://codeload.github.com/openharmony/interface_sdk_c/tar.gz/$SDK_SHA" "$tgz" || {
            rm -f "$tgz"
            return 1
        }
        rm -rf "$CACHE/unpack"
        mkdir -p "$CACHE/unpack"
        tar xzf "$tgz" -C "$CACHE/unpack" || return 1
        unpacked=$(find "$CACHE/unpack" -mindepth 1 -maxdepth 1 -type d | head -1)
        mv "$unpacked" "$SRCROOT"
        rm -rf "$CACHE/unpack" "$tgz"
    fi

    # EGL types: only when the host has none. sdlop_egl_dyn.h needs the *types* to
    # compile the GL backend even though libEGL is dlopen-ed at run time.
    if [ ! -f "$OUT/EGL/egl.h" ]; then
        sys_egl=$(printf '#include <EGL/egl.h>\n' | "$CC_BIN" -E -x c - >/dev/null 2>&1 && echo yes || echo no)
        if [ "$sys_egl" = yes ]; then
            say "using the system EGL headers"
        else
            say "no system EGL headers; fetching Khronos EGL-Registry/api @ $EGL_SHA..."
            mkdir -p "$OUT/EGL" "$OUT/KHR"
            egl_ok=1
            for f in EGL/egl.h EGL/eglext.h EGL/eglplatform.h KHR/khrplatform.h; do
                api_raw KhronosGroup/EGL-Registry "api/$f" "$EGL_SHA" "$OUT/$f" || { rm -f "$OUT/$f"; egl_ok=0; }
            done
            [ "$egl_ok" -eq 1 ] || return 1
        fi
    fi

    # Resolve the include closure: ask the compiler what is missing, install
    # the right file for it (see find_candidate), ask again. Success means
    # the probe compiles - a non-missing failure stops the loop loudly
    # instead of being reported as a resolved closure.
    i=0
    while [ "$i" -lt 300 ]; do
        i=$((i + 1))
        report=$(probe_missing "$OUT")
        if [ -z "$report" ]; then
            if probe_ok "$OUT"; then
                say "include closure resolved ($i probes)"
                return 0
            fi
            echo "fetch_ohos_headers: probe misses no files but still fails to compile:" >&2
            probe_compile "$OUT" >&2
            return 1
        fi
        miss=${report%%|*}
        includer=${report#*|}
        found=$(find_candidate "$miss" "$includer")
        if [ -z "$found" ]; then
            echo "fetch_ohos_headers: '$miss' is not in interface_sdk_c @ $SDK_SHA; cannot continue" >&2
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
