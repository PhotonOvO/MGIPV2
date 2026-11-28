#!/usr/bin/env bash
# White-furnace energy check for the RTGI T0.1 PI convention (MGIP_RTGI_FURNACE).
#
# Each mode renders Sponza under a uniform white sky (sun off) and reads back the
# RTGI irradiance target, comparing against the expected value:
#   miss    - near-zero ray length, every ray misses      -> E = PI on all pixels
#   hit     - rays hit geometry, instance albedo forced 1 -> E = PI (energy conserving)
#   hitgray - rays hit geometry, instance albedo 0.5      -> mean E < PI (albedo applied)
#   normal  - real env/sun/instance buffer (no furnace)   -> non-zero GI (not black)
#
# Usage: tools/run_rtgi_furnace.sh [miss|hit|hitgray|normal|all]   (default: all)
# Full per-run logs are kept at /tmp/rtgi_furnace_<mode>.log for inspection.
set -u
cd "$(dirname "$0")/.."

BIN=build-macos-xcode26/Debug/Demo
if [ ! -x "$BIN" ]; then
  echo "Demo binary not found: $BIN"
  echo "Build first: cmake --build build-macos-xcode26 --config Debug --target Demo"
  exit 1
fi

run() {
  local mode="$1" envval="$2"
  local log="/tmp/rtgi_furnace_${mode}.log"
  MGIP_RTGI_FURNACE="$envval" "$BIN" \
    --backend=metal --automation=csm-translate-stop --no-ui --auto-exit \
    --warmup-frames=8 --motion-frames=8 --hold-frames=12 >"$log" 2>&1
  local line
  line=$(grep -E 'RTGI-furnace] mode' "$log" | tail -1)
  printf '%-8s %s\n' "$mode" "${line:-<no readback verdict; inspect $log>}"
}

case "${1:-all}" in
  miss)    run miss 1 ;;
  hit)     run hit hit ;;
  hitgray) run hitgray hitgray ;;
  normal)  run normal normal ;;
  all)     run miss 1; run hit hit; run hitgray hitgray; run normal normal ;;
  *) echo "unknown mode: $1 (use miss|hit|hitgray|normal|all)"; exit 1 ;;
esac