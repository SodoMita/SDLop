#!/usr/bin/env bash
# Compare the two headless Wayland compositors this project can run its
# wayland tests against. Measures, per compositor:
#   1. time from exec to the client socket being connectable
#   2. wall time of the 31 wayland tests against it
#   3. pass/fail of those tests
# Run with: bench-compositors.sh <build-dir>
set -uo pipefail

BUILD="${1:?usage: bench-compositors.sh <build-dir>}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
CONF_DIR=/tmp/sway-bench-conf
mkdir -p "$CONF_DIR"
# A single 1280x720 output, so the tests see a known geometry. The default
# headless output name is HEADLESS-1; the wildcard covers wlroots renames.
printf 'output * resolution 1280x720\n' > "$CONF_DIR/config"

start_weston() {
  XDG_RUNTIME_DIR="$1" weston --backend=headless-backend.so --socket=ci-wayland \
      --width=1280 --height=720 --idle-time=0
}
start_sway() {
  XDG_RUNTIME_DIR="$1" WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 \
      WLR_RENDERER=pixman sway -c "$CONF_DIR/config"
}

measure() {
  local name="$1" sock="$2" starter="$3"
  local xdg="/tmp/xdg-bench-$name"
  rm -rf "$xdg"; mkdir -p -m 700 "$xdg"

  local t0 t1 pid
  t0=$(date +%s%N)
  "$starter" "$xdg" > "/tmp/bench-$name.log" 2>&1 &
  pid=$!
  local ok=0
  for _ in $(seq 600); do
    if [ -S "$xdg/$sock" ]; then ok=1; break; fi
    sleep 0.02
  done
  t1=$(date +%s%N)
  if [ "$ok" -ne 1 ]; then
    echo "  $name: FAILED to start (see /tmp/bench-$name.log)"
    kill "$pid" 2>/dev/null
    return 1
  fi
  local start_ms=$(( (t1 - t0) / 1000000 ))

  # The suite, against this compositor only.
  local tr0 tr1
  tr0=$(date +%s%N)
  ( cd "$BUILD" && XDG_RUNTIME_DIR="$xdg" WAYLAND_DISPLAY="$sock" \
      SDLOP_TEST_STRICT=1 LIBGL_ALWAYS_SOFTWARE=1 \
      ctest --output-on-failure --timeout 120 -j"$(nproc)" -R '^test_wayland' \
        > "/tmp/bench-$name-ctest.log" 2>&1 )
  local rc=$?
  tr1=$(date +%s%N)
  local run_ms=$(( (tr1 - tr0) / 1000000 ))
  local pass
  pass=$(grep -oE '[0-9]+% tests passed[^,]*' "/tmp/bench-$name-ctest.log" | head -1)

  printf '  %-8s start %4d ms   tests %5d ms   %s\n' \
         "$name" "$start_ms" "$run_ms" "${pass:-<no result>}"
  kill "$pid" 2>/dev/null
  wait "$pid" 2>/dev/null
  sleep 0.5
  return $rc
}

echo "=== server startup (exec -> socket connectable) and the 31 wayland tests ==="
for round in 1 2 3; do
  echo "round $round"
  measure weston ci-wayland start_weston
  measure sway   wayland-1  start_sway
done
