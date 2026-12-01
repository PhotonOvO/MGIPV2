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

# The camera matters. This used to run on --automation=csm-translate-stop, i.e. the CSM shadow
# demo view, so the energy identity was verified on a view that never exercises an enclosed
# interior: it could pass while the GI view was leaving 6% of the frame at zero. Default is now
# the GI reference view; override with MGIP_FURNACE_VIEW to inspect another camera.
VIEW="${MGIP_FURNACE_VIEW:-rt-sponza-cloister}"

run() {
  local mode="$1" envval="$2"
  local log="/tmp/rtgi_furnace_${mode}.log"
  MGIP_RTGI_FURNACE="$envval" "$BIN" \
    --backend=metal --automation="$VIEW" --no-ui --auto-exit \
    --warmup-frames=8 --motion-frames=8 --hold-frames=12 >"$log" 2>&1
  local line
  line=$(grep -E 'RTGI-furnace] mode' "$log" | tail -1)
  printf '%-8s %s\n' "$mode" "${line:-<no readback verdict; inspect $log>}"
}

run_ref() {
  local mode="$1" envval="$2"
  local log="/tmp/rtgi_furnace_${mode}.log"
  local pfm="/tmp/rtgi_furnace_${mode}.pfm"
  rm -f "$pfm"
  MGIP_RTGI_FURNACE="$envval" "$BIN" \
    --backend=metal --automation="$VIEW" --pt-reference --pt-ref-samples=8 \
    --no-ui --auto-exit --hidden-window \
    --warmup-frames=4 --motion-frames=1 --hold-frames=10 \
    --dump-frame-hdr="$pfm" >"$log" 2>&1
  if [ ! -f "$pfm" ]; then
    printf '%-10s <no PFM dump; inspect %s>\n' "$mode" "$log"
    return 1
  fi
  python3 - "$mode" "$pfm" <<'PYEOF'
import math, sys, numpy as np
mode, path = sys.argv[1], sys.argv[2]
with open(path, 'rb') as f:
    f.readline()
    d = f.readline().split()
    w, h = (map(int, d[0].decode().split('x')) if len(d) == 1 else map(int, d))
    sc = float(f.readline())
    img = np.frombuffer(f.read(), dtype='<f4' if sc < 0 else '>f4').reshape(h, w, 3)

if mode == 'refwhite':
    e = img.mean(axis=2) * math.pi
    mean_e = float(e.mean())
    near_pi = float((np.abs(e - math.pi) <= math.pi * 0.01).mean() * 100.0)
    ok = abs(mean_e - math.pi) <= math.pi * 0.01 and near_pi >= 99.9
    print(f"{mode:<10} [Ref-furnace] meanE={mean_e:.5f} expected={math.pi:.5f} nearPI={near_pi:.2f}% => {'PASS' if ok else 'FAIL'}")
    sys.exit(0 if ok else 1)
else:
    surf = (img[:, :, 0] > 0.5) & (img[:, :, 1] < 0.5)
    if not surf.any():
        print(f"{mode:<10} [Ref-furnace] no tinted surface pixels found => FAIL")
        sys.exit(1)
    gr = float((img[:, :, 1][surf] / np.maximum(img[:, :, 0][surf], 1e-6)).mean())
    br = float((img[:, :, 2][surf] / np.maximum(img[:, :, 0][surf], 1e-6)).mean())
    ok = abs(gr - 0.25) <= 0.005 and abs(br - 0.25) <= 0.005
    print(f"{mode:<10} [Ref-furnace] surfaces={int(surf.sum())} G/R={gr:.5f} B/R={br:.5f} expected=0.25000 => {'PASS' if ok else 'FAIL'}")
    sys.exit(0 if ok else 1)
PYEOF
  local rc=$?
  rm -f "$pfm"
  return $rc
}

case "${1:-all}" in
  miss)      run miss 1 ;;
  hit)       run hit hit ;;
  hitgray)   run hitgray hitgray ;;
  normal)    run normal normal ;;
  refwhite)  run_ref refwhite hit ;;
  reftinted) run_ref reftinted hitcolor ;;
  all)
    run miss 1
    run hit hit
    run hitgray hitgray
    run normal normal
    run_ref refwhite hit
    run_ref reftinted hitcolor
    ;;
  *) echo "unknown mode: $1 (use miss|hit|hitgray|normal|refwhite|reftinted|all)"; exit 1 ;;
esac