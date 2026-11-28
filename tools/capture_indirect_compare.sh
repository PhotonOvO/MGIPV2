#!/usr/bin/env bash
# Captures indirect-lighting comparison screenshots from the Sponza 2nd-floor unlit
# cloister camera (--automation=rt-sponza-cloister).
#
# Usage: tools/capture_indirect_compare.sh [output_dir]
set -euo pipefail
cd "$(dirname "$0")/.."

BIN=build-macos-xcode26/Debug/Demo
OUT_DIR="${1:-/tmp/mgip_indirect_compare}"
mkdir -p "$OUT_DIR"

if [ ! -x "$BIN" ]; then
  echo "Demo binary not found: $BIN"
  exit 1
fi

capture() {
  local tag="$1"
  shift
  local out_png="$OUT_DIR/sponza_cloister_${tag}.png"
  local log_file="$OUT_DIR/sponza_cloister_${tag}.log"
  "$BIN" --backend=metal --automation=rt-sponza-cloister \
    --no-ui --auto-exit \
    --warmup-frames=24 --motion-frames=4 --hold-frames=20 \
    --dump-frame="$out_png" "$@" >"$log_file" 2>&1
  echo "[$tag] wrote $out_png"
}

capture "nogi" --no-ddgi
capture "flax_ddgi"
capture "rtao_rt_direct" --rtao --rt-direct --no-ddgi
capture "hybrid_rt" --rtgi

rm -rf Cache/
ls -lh "$OUT_DIR"/sponza_cloister_*.png
