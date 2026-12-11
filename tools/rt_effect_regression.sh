#!/usr/bin/env bash
# Effect regression harness (feature 002, serial chain E1).
#
# One command that reproduces every number the remaining effect work quotes, so a change can never be
# judged against a number from a different build, a stale reference or a different warmup. Each line is a
# pre-declared acceptance metric, not an estimate.
#
# Usage: bash tools/rt_effect_regression.sh [--no-build]
#   --no-build   skip the Release rebuild (numbers then describe the existing binary)
# RUN_DIR must be a new directory; all frames/logs/status are private to it. Defaults use mktemp.
# DEMO_OVERRIDE explicitly selects another executable (use --no-build); synthetic test executables
# validate harness contracts only and must never be reported as backend runtime evidence.
#
# Prerequisites produced once (current cameras/budgets/hashes: docs/pt-reference-views.md):
#   captures/pt_reference/sponza_cloister_ref8192.pfm     canonical Sponza reference, 8192 spp
#   captures/pt_reference/emitter_room_ref1024.pfm        emitter-room reference, 1024 spp
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1

# Explicit alternate executable selection supports bounded capture-failure tests without replacing Demo.
# Tests using a synthetic executable are harness-contract evidence, never Metal runtime evidence.
DEMO=${DEMO_OVERRIDE:-build-macos-xcode26/Release/Demo}
REF_SPONZA=${REF_SPONZA_OVERRIDE:-captures/pt_reference/sponza_cloister_ref8192.pfm}
REF_ROOM=${REF_ROOM_OVERRIDE:-captures/pt_reference/emitter_room_ref1024.pfm}
REF_MULTILIGHT=${REF_MULTILIGHT_OVERRIDE:-captures/pt_reference/multilight_ref512.pfm}
# Historical D4 reference row. The current RT default is 8 vertices, so the 4b reference is NOT a
# currently matched-depth estimator. Keep the existing comparison/gate, with both budgets explicit.
REF_ROOM_4B=captures/pt_reference/emitter_room_ref4b_1024.pfm
# Task 3 bullet 2: extra fixed views so a change that only degrades one part of the scene cannot hide
# behind the whole-frame mean. See captures/pt_reference/sponza_extra_views.txt.
REF_DARK=${REF_DARK_OVERRIDE:-captures/pt_reference/sponza_dark_corridor_ref1024.pfm}
REF_BALCONY=${REF_BALCONY_OVERRIDE:-captures/pt_reference/sponza_balcony_ref1024.pfm}
ROOM=tests/assets/emitter_room/emitter_room.gltf
BASE=/tmp/effect_regression
RUN_ID=${RUN_ID:-$(date +%Y%m%d_%H%M%S)}
# Claim a fresh directory atomically. Never truncate evidence from a previous run, even on failure.
if [ -n "${RUN_DIR:-}" ]; then
  mkdir -p "$(dirname "$RUN_DIR")" || exit 2
  mkdir "$RUN_DIR" || { echo "FATAL: RUN_DIR must be new: $RUN_DIR" >&2; exit 2; }
else
  mkdir -p "$BASE/runs" || exit 2
  RUN_DIR=$(mktemp -d "$BASE/runs/${RUN_ID}_XXXXXX") || exit 2
fi
RUN_DIR=$(cd "$RUN_DIR" && pwd) || exit 2
OUT="$RUN_DIR/frames"
STATUS="$RUN_DIR/regression_status.txt"
mkdir -p "$OUT" "$RUN_DIR/failures" "$RUN_DIR/logs" || exit 2
PHASE=initialization
ERROR=""
FURNACE_PASS=-1 FURNACE_RC=-1 CONTRACT_RC=-1 BOUNDARY_PASS=-1 BOUNDARY_RC=-1 FAILED_SCENE=-1
GIT_HEAD=$(git rev-parse HEAD 2>/dev/null || echo unknown)
GIT_DIRTY=$(git status --porcelain 2>/dev/null | wc -l | tr -d ' ')
printf 'run id     : %s\ngit head   : %s\ngit dirty  : %s files\nstarted    : %s\nevidence   : %s\n' \
  "$RUN_ID" "$GIT_HEAD" "$GIT_DIRTY" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$RUN_DIR" > "$RUN_DIR/run.txt"
printf 'Profile: Metal, 1920x1080; default RT pose=8,6.2,-5.2 yaw168 pitch-5; RT vertices8, scale1, 4 diffuse/4 reflection rays where enabled (source defaults/preset). Per-capture camera overrides and frame budgets follow.\n' > "$RUN_DIR/captures.txt"
printf '{"schema":"mgif-effect-regression-v2","status":"RUNNING","rows":[],"failed":[]}\n' > "$RUN_DIR/metrics.json"

finish() {
  local original_rc=$?
  trap - EXIT
  python3 - "$RUN_DIR" "$original_rc" "$PHASE" "$ERROR" "$FURNACE_PASS" "$FURNACE_RC" \
    "$CONTRACT_RC" "$BOUNDARY_PASS" "$BOUNDARY_RC" "$FAILED_SCENE" <<'FINALPY'
import datetime, json, sys
from pathlib import Path
run = Path(sys.argv[1]); rc = int(sys.argv[2]); phase, error = sys.argv[3:5]
fp, fr, cr, bp, br, scene = map(int, sys.argv[5:])
try:
    data = json.loads((run / "metrics.json").read_text())
except (OSError, ValueError):
    data = {"rows": [], "failed": []}
    error = error or "metrics artifact unavailable/invalid"
    rc = rc or 2
data["image_status"] = data.get("status", "unavailable")
failed = data.setdefault("failed", [])
for bad, name in [(fp >= 0 and (fp != 4 or fr != 0), "furnace"),
                  (cr > 0, "framework contract"), (bp >= 0 and (bp != 3 or br != 0), "RHI boundary"),
                  (scene == 1, "default scene load")]:
    if bad and name not in failed:
        failed.append(name)
if error and error not in failed:
    failed.append(error)
complete = data.get("status") == "PASS" and fp == 4 and fr == 0 and cr == 0 and bp == 3 and br == 0 and scene == 0
if rc == 0 and not complete:
    rc = 2 if data.get("status") != "FAIL" else 1
    failed.append("incomplete validation" if data.get("status") != "FAIL" else "image metric failure")
data.update(schema="mgif-effect-regression-v2", status="PASS" if rc == 0 else "FAIL", exit_code=rc,
            phase=phase, error=error or None, gates={"furnace_pass":fp,"furnace_exit":fr,"contract_exit":cr,
            "boundary_pass":bp,"boundary_exit":br,"scene_failed":scene})
(run / "metrics.json").write_text(json.dumps(data, indent=2, allow_nan=False) + "\n")
with (run / "run.txt").open("a") as out:
    out.write(f"finished   : {datetime.datetime.now(datetime.timezone.utc).isoformat()}\n"
              f"phase      : {phase}\nfurnace    : {fp}/4 rc={fr}\ncontract   : rc={cr}\n"
              f"boundary   : {bp}/3 rc={br}\nstatus     : {data['status']}\nerror      : {error}\nexit code  : {rc}\n")
sys.exit(rc)
FINALPY
  local final_rc=$?
  if [ "$final_rc" -eq 0 ]; then echo "VERDICT: PASS ($RUN_DIR)"; else echo "VERDICT: FAIL rc=$final_rc ($RUN_DIR)"; fi
  exit "$final_rc"
}
trap finish EXIT
fail() { local code=$1; shift; ERROR="$*"; echo "FATAL: $ERROR" >&2; exit "$code"; }

PHASE=build
if [ "${1:-}" != "--no-build" ]; then
  echo "== building Release =="
  (cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release) > "$RUN_DIR/build.log" 2>&1 \
    || fail 1 "Release build failed (see $RUN_DIR/build.log)"
fi
[ -x "$DEMO" ] || fail 2 "Demo is not executable: $DEMO"
DEMO_SHA=$(shasum -a 256 "$DEMO" | awk '{print $1}') || fail 2 "cannot hash Demo: $DEMO"
printf 'binary     : %s sha256=%s\nbinary override: %s\n' "$DEMO" "$DEMO_SHA" "${DEMO_OVERRIDE:+explicit}" >> "$RUN_DIR/run.txt"

PHASE=reference-preflight
python3 - "$RUN_DIR" "$REF_SPONZA" "$REF_ROOM" "$REF_MULTILIGHT" "$REF_ROOM_4B" "$REF_DARK" "$REF_BALCONY" <<'REFMETA'
import hashlib, json, sys
from pathlib import Path
run=Path(sys.argv[1]); samples=[8192,1024,512,1024,1024,1024]; vertices=[8,8,8,4,8,8]
rows=[]
with (run/'captures.txt').open('a') as out:
    for name, path, spp, depth in zip(['cloister','room','multilight','room_4b','dark','balcony'], sys.argv[2:], samples, vertices):
        p=Path(path); exists=p.is_file(); digest=hashlib.sha256(p.read_bytes()).hexdigest() if exists else None
        rows.append({'case':name,'path':str(p),'exists':exists,'sha256':digest,'spp':spp,'vertices':depth})
        out.write(f'reference {name}: path={p} sha256={digest} spp={spp} vertices={depth} exists={exists}\n')
(run/'references.json').write_text(json.dumps(rows,indent=2)+'\n')
REFMETA
[ "$?" -eq 0 ] || fail 2 "reference metadata failed"
for f in "$REF_SPONZA" "$REF_ROOM" "$REF_MULTILIGHT" "$REF_ROOM_4B" "$REF_DARK" "$REF_BALCONY"; do
  [ -f "$f" ] || fail 1 "missing reference $f"
done

capture() { # tag, then arguments
  local tag=$1; shift
  PHASE="capture:$tag"
  printf '%s\t%s --backend=metal --hidden-window --no-ui --auto-exit %s --dump-frame-hdr=%s\n' \
    "$tag" "$DEMO" "$*" "$OUT/$tag.pfm" >> "$RUN_DIR/captures.txt"
  local app_rc=0
  "$DEMO" --backend=metal --hidden-window --no-ui --auto-exit "$@" \
    --dump-frame-hdr="$OUT/$tag.pfm" > "$RUN_DIR/logs/$tag.log" 2>&1 || app_rc=$?
  printf 'capture %s: app_exit=%s frame=%s log=%s\n' "$tag" "$app_rc" "$OUT/$tag.pfm" "$RUN_DIR/logs/$tag.log" >> "$RUN_DIR/run.txt"
  if [ "$app_rc" -ne 0 ] || [ ! -s "$OUT/$tag.pfm" ]; then
    if [ -s "$OUT/$tag.pfm" ]; then cp "$OUT/$tag.pfm" "$RUN_DIR/failures/" || fail 2 "cannot preserve failed capture $tag"; fi
    fail 2 "capture '$tag' failed (app_exit=$app_rc, fresh frame required; see $RUN_DIR/logs/$tag.log)"
  fi
}

echo "== capturing =="
capture sponza_s8 --automation=rt-sponza-cloister --intro-step=8 --no-test-lights --ibl \
  --warmup-frames=8 --motion-frames=2 --hold-frames=300
capture sponza_s2 --automation=rt-sponza-cloister --intro-step=2 --no-test-lights --ibl \
  --warmup-frames=6 --motion-frames=2 --hold-frames=200
capture sponza_s3 --automation=rt-sponza-cloister --intro-step=3 --no-test-lights --ibl \
  --warmup-frames=6 --motion-frames=2 --hold-frames=200
capture room_s4 --automation=rt-sponza-cloister --scene=$ROOM --intro-step=4 --no-test-lights --ibl \
  --warmup-frames=6 --motion-frames=2 --hold-frames=200
capture room_s8 --automation=rt-sponza-cloister --scene=$ROOM --intro-step=8 --no-test-lights --ibl \
  --warmup-frames=6 --motion-frames=2 --hold-frames=200
capture room_s8ns --automation=rt-sponza-cloister --scene=$ROOM --intro-step=8 --no-sharc \
  --no-test-lights --ibl --warmup-frames=6 --motion-frames=2 --hold-frames=200
capture lit_s8 --automation=rt-sponza-cloister --intro-step=8 --with-test-lights --static-test-lights --ibl \
  --warmup-frames=8 --motion-frames=2 --hold-frames=120
capture view_dark --automation=rt-sponza-cloister --intro-step=8 --no-test-lights --ibl \
  --camera-pos=8,1.7,-12 --camera-yaw=0 --camera-pitch=0 \
  --warmup-frames=8 --motion-frames=2 --hold-frames=300
capture view_balcony --automation=rt-sponza-cloister --intro-step=8 --no-test-lights --ibl \
  --camera-pos=0,10,0 --camera-yaw=90 --camera-pitch=-40 \
  --warmup-frames=8 --motion-frames=2 --hold-frames=300

echo
PHASE=metrics
python3 - "$OUT" "$REF_SPONZA" "$REF_ROOM" "$REF_MULTILIGHT" "$REF_ROOM_4B" "$STATUS" \
  "$REF_DARK" "$REF_BALCONY" "$RUN_DIR" > "$RUN_DIR/metrics.log" 2>&1 <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, "tools")
from rt_step_parity import load_pfm, stats  # noqa: E402

out, ref_sponza, ref_room, ref_multilight, ref_room_4b = (Path(sys.argv[1]), Path(sys.argv[2]),
                                                          Path(sys.argv[3]), Path(sys.argv[4]),
                                                          Path(sys.argv[5]))
status_path = Path(sys.argv[6])
ref_dark, ref_balcony = Path(sys.argv[7]), Path(sys.argv[8])
run_dir = Path(sys.argv[9])
METRICS = []


FAILED = []


def record_metric(info, images):
    import shutil
    info['ok'] = bool(info['ok'])
    METRICS.append(info)
    if not info['ok']:
        FAILED.append(info['row'])
        for image in images:
            # A failed preservation is an infrastructure failure, never silently accepted.
            source = out / image
            shutil.copy2(source, run_dir / 'failures' / source.name)


# Only this run's outputs exist here. Reject malformed/non-finite or resolution-mismatched inputs
# before aggregate statistics could accidentally hide them. No lighting gate is changed.
import numpy as np
expected_shape = load_pfm(out / 'sponza_s8.pfm').shape
for path in list(out.glob('*.pfm')) + [ref_sponza, ref_room, ref_multilight, ref_room_4b, ref_dark, ref_balcony]:
    data = load_pfm(path)
    if data.shape != expected_shape or not np.isfinite(data).all():
        raise ValueError(f'invalid image/reference {path}: shape={data.shape}, expected={expected_shape}, finite={bool(np.isfinite(data).all())}')


def row(label, image, reference, gate):
    s, r = stats(out / image), stats(reference)
    p50 = (s["p50"] / r["p50"] - 1.0) * 100.0
    nb = s["near_black_pct"] - r["near_black_pct"]
    ch = (s["mean_chroma"] / r["mean_chroma"] - 1.0) * 100.0
    ok = gate(p50, nb, ch)
    print(f"{label:<28} p50 {p50:+7.1f}%  near-black {nb:+6.2f} pp  chroma {ch:+6.1f}%   {'PASS' if ok else 'FAIL'}  (gate {gate.description})")
    record_metric({"row": label, "image": str(out / image), "reference": str(reference),
                    "p50_pct": round(float(p50), 2), "near_black_pp": round(float(nb), 3),
                    "chroma_pct": round(float(ch), 2), "domain": "display: engine_display ACES+gamma2.2",
                    "gate": gate.description, "ok": bool(ok)}, [image])
    return ok


def gate(p50, nb, ch):
    return abs(p50) <= 15.0 and nb <= 2.0 and abs(ch) <= 15.0


gate.description = "|p50|<=15, nb<=+2pp, |chroma|<=15"
row("Sponza Step 8 (canonical)", "sponza_s8.pfm", ref_sponza, gate)
# D1 (2026-12-06): SC-001/002 are gates on the FINAL step. Step 2 is the diffuse-GI teaching step and is
# exempt from them by decision D1, but it must not drift: its gap to Step 3 (the first step that adds
# reflections) and its near-black rate are guarded instead, so a step-2-only regression cannot hide behind
# the carve-out.
step2_gap_ok = True
s2, s3, rcanon = stats(out / "sponza_s2.pfm"), stats(out / "sponza_s3.pfm"), stats(ref_sponza)
gap = (s2["p50"] / rcanon["p50"] - 1.0) * 100.0 - (s3["p50"] / rcanon["p50"] - 1.0) * 100.0
nb2 = s2["near_black_pct"] - rcanon["near_black_pct"]
# The band is asset-dependent: it encodes "Step 3 adds the reflection lane". Since 2026-12-08 the Sponza
# asset carries a perfect mirror (node sponza:sponza_68 -> material sponza:bricks1_mirror, metallic 1 /
# roughness 0), which makes Step 3's reflection contribution much larger, so the calibrated gap moved from
# -6.7 pp to +16.0 pp. The marker file records which asset the references were generated from; re-derive the
# band whenever the Sponza asset changes, because this is a *relative* guard, not an absolute comparison.
import os
mirror_asset = (Path("captures/pt_reference/sponza_mirror_asset.marker")).exists()
# Re-derived twice on 2026-12-08: the vertex budget went 4 -> 8 (Step 3 carries the extra bounces, +16.0 ->
# +9.2 pp) and then the RTGI trace resolution went 0.5 -> 1.0 (the reflection lane is no longer blurred by
# upsampling, +9.2 -> +14.4 pp). Step 2 itself never changed - it has no reflection lane. This guard is
# relative on purpose: it only asserts "Step 3 buys a lot", so it must be re-derived with the asset/quality
# settings, not treated as a fixed reference comparison.
gap_min = float(os.environ.get("STEP2_GAP_MIN", 10.0 if mirror_asset else -9.0))
gap_max = float(os.environ.get("STEP2_GAP_MAX", 19.0 if mirror_asset else -4.0))
# The near-black half of the guard is also asset-dependent: a mirror wall is *black* in Step 2 because that
# step has no reflection lane at all, so with the mirror asset Step 2 sits +10.2 pp above the reference's
# near-black rate by construction. Guarded as a drift band around that value instead of the diffuse-asset 3.5.
nb2_max = float(os.environ.get("STEP2_NB_MAX", 13.0 if mirror_asset else 3.5))
step2_gap_ok = (gap_min <= gap <= gap_max) and nb2 <= nb2_max
print(f"{'Step 2 (D1 carve-out guard)':<28} gap-to-Step3 {gap:+6.1f} pp (expect {gap_min:+.0f}..{gap_max:+.0f})  near-black {nb2:+6.2f} pp (<=+{nb2_max:.1f})   {'PASS' if step2_gap_ok else 'FAIL'}")
record_metric({"row":"Step 2 carve-out guard", "gap_to_step3_pp":float(gap), "near_black_pp":float(nb2),
               "gap_band_pp":[gap_min,gap_max], "near_black_max_pp":nb2_max,
               "domain":"display", "ok":step2_gap_ok}, ['sponza_s2.pfm','sponza_s3.pfm'])
row("Emitter room Step 4", "room_s4.pfm", ref_room, gate)
# D4 acceptance: the cache-free steps are judged at their own vertex budget; the 8-bounce reference stays
# the base for Steps 6-8 (where the cache supplies the tail).
row("Emitter room Step 4 (D4, matched 4b)", "room_s4.pfm", ref_room_4b, gate)
row("Emitter room Step 8", "room_s8.pfm", ref_room, gate)
row("Emitter room Step 8 --no-sharc", "room_s8ns.pfm", ref_room, gate)
# 128-light row uses the *mean* luminance ratio and a p99.9 tail check, not p50: once the reference
# carries local-light specular (E4) its median sits inside the highlights, so p50 is dominated by a
# handful of bright pixels and reads -23% while the mean is -10%. Both numbers are printed.
MIRROR_ROI = (slice(230, 420), slice(1000, 1500))

def multilight_row():
    import numpy as np
    ours = load_pfm(str(out / "lit_s8.pfm"))
    ref = load_pfm(str(ref_multilight))
    lo = ours[..., 0] * 0.2126 + ours[..., 1] * 0.7152 + ours[..., 2] * 0.0722
    lr = ref[..., 0] * 0.2126 + ref[..., 1] * 0.7152 + ref[..., 2] * 0.0722
    mean = (float(lo.mean()) / float(lr.mean()) - 1.0) * 100.0
    tail = (float(np.percentile(lo, 99.9)) / float(np.percentile(lr, 99.9)) - 1.0) * 100.0
    p50 = (stats(out / "lit_s8.pfm")["p50"] / stats(ref_multilight)["p50"] - 1.0) * 100.0
    # Since the asset carries a mirror, the far-wall ROI is a different surface class (a roughness-0 metal),
    # so it is gated separately (mirror ROI row) and excluded here. Otherwise one surface class would dominate
    # this frame-level number and hide a real regression elsewhere.
    keep = np.ones(lo.shape, dtype=bool)
    keep[MIRROR_ROI] = False
    mean_ex = (float(lo[keep].mean()) / float(lr[keep].mean()) - 1.0) * 100.0
    tail_ex = (float(np.percentile(lo[keep], 99.9)) / float(np.percentile(lr[keep], 99.9)) - 1.0) * 100.0
    ok = abs(mean_ex) <= 15.0 and abs(tail_ex) <= 30.0
    print(f"{'128 static lights Step 8':<28} mean {mean_ex:+7.1f}%  p99.9 {tail_ex:+6.1f}%   {'PASS' if ok else 'FAIL'}  (gate |mean|<=15, |p99.9|<=30, mirror ROI excluded; mirror-inclusive mean {mean:+.1f}%, p50 {p50:+.1f}%)")
    record_metric({"row":"128 static lights Step 8", "mean_pct":mean_ex, "p99_9_pct":tail_ex,
                   "mean_inclusive_pct":mean, "p99_9_inclusive_pct":tail, "p50_display_pct":float(p50),
                   "domain":"linear HDR luminance", "mean_abs_gate_pct":15, "p99_9_abs_gate_pct":30,
                   "reference":str(ref_multilight), "mirror_ROI_excluded":True, "ok":ok}, ['lit_s8.pfm'])


multilight_row()
print()
s8 = stats(out / "room_s8.pfm")["p50"]
s8ns = stats(out / "room_s8ns.pfm")["p50"]
# D2 originally measured the 4-vertex tail. At the current 8-vertex budget, keep the existing -1..+4%
# configuration diagnostic below; do not reuse the historical +6% magnitude or infer a cache cause from
# this aggregate alone (feature 003 T001/T002/T003).
# E6 (2026-12-06): region budget. The shipping step must not favour one region: vault, far wall and floor
# are all gated at +/-15% against the canonical reference, so a regression that only darkens (or brightens)
# the far field cannot hide behind the frame-level median.
img8 = load_pfm(str(out / "sponza_s8.pfm"))
ref8 = load_pfm(ref_sponza)
def _luma(a):
    return a[..., 0] * 0.2126 + a[..., 1] * 0.7152 + a[..., 2] * 0.0722
_l8, _lr = _luma(img8), _luma(ref8)
# The far-wall ROI *is* the mirror wall (node sponza:sponza_68 / material sponza:bricks1_mirror) in this
# camera, so it is both part of the region budget and tracked on its own with its own baseline.
regions = {"vault": (slice(20, 300), slice(700, 1500)),
           "far wall (mirror)": MIRROR_ROI,
           "floor": (slice(800, 1075), slice(700, 1500))}
parts, regions_ok, region_values = [], True, {}
for name, sl in regions.items():
    d = (_l8[sl].mean() / _lr[sl].mean() - 1.0) * 100.0
    regions_ok = regions_ok and abs(d) <= 15.0
    region_values[name] = float(d)
    parts.append(f"{name} {d:+.0f}%")
print(f"{'Step 8 region budget':<28} " + "  ".join(parts) + f"   {'PASS' if regions_ok else 'FAIL'}")
record_metric({"row":"Step 8 region budget", "region_mean_pct":region_values, "abs_gate_pct":15,
               "domain":"linear HDR luminance", "ok":regions_ok}, ['sponza_s8.pfm'])
# Mirror-surface track: a perfect mirror (F0 = 1, roughness = 0) needs the vertex tail more than a diffuse
# surface does, so this row exists to keep that surface class honest as the bounce budget changes.
_mirror_dev = (_l8[MIRROR_ROI].mean() / _lr[MIRROR_ROI].mean() - 1.0) * 100.0
_mirror_ok = abs(_mirror_dev) <= 15.0
print(f"{'Mirror ROI (roughness 0 metal)':<28} {_mirror_dev:+7.1f}%   {'PASS' if _mirror_ok else 'FAIL'}  (gate |dev|<=15; 4-bounce budget read -20%, 8-bounce -9%)")
record_metric({"row":"Mirror ROI", "mean_pct":float(_mirror_dev), "abs_gate_pct":15,
               "domain":"linear HDR luminance", "ok":_mirror_ok}, ['sponza_s8.pfm'])

tail = (s8 / s8ns - 1.0) * 100.0
# Re-derived 2026-12-08: at a 4-vertex budget the cache supplied the missing tail (+4.9%); at 8 vertices the
# traced path already has that depth, so the cache's marginal contribution collapses to ~0. The diagnostic now
# guards the *direction* (the cache must not hurt, and a silent bypass would show up as a large swing either
# way) rather than a magnitude that only made sense at the old budget.
tail_ok = -1.0 <= tail <= 4.0
print(f"SHaRC tail contribution (diagnostic, expect -1..+4% at the 8-vertex budget): {tail:+.1f}%   {'PASS' if tail_ok else 'FAIL'}")
record_metric({"row":"SHaRC tail diagnostic", "pct":float(tail), "band_pct":[-1,4],
               "domain":"display p50", "ok":tail_ok}, ['room_s8.pfm','room_s8ns.pfm'])

# Task 3 bullet 2: two extra fixed views, gated per band so a regression confined to one part of the
# frame cannot hide behind the whole-frame mean. Both current 1024-spp views use the unchanged
# +/-12% mean/band guards below; the old -27.4% corridor reading was retracted in feature 003 T001.
def view_row(label, image, reference, band_gate):
    img, ref = load_pfm(str(image)), load_pfm(str(reference))
    li = img[..., 0] * 0.2126 + img[..., 1] * 0.7152 + img[..., 2] * 0.0722
    lr = ref[..., 0] * 0.2126 + ref[..., 1] * 0.7152 + ref[..., 2] * 0.0722
    h = li.shape[0]
    mean_d = (li.mean() / lr.mean() - 1.0) * 100.0
    parts, ok = [], abs(mean_d) <= band_gate
    for name, sl in (("top", slice(0, h // 3)), ("middle", slice(h // 3, 2 * h // 3)),
                     ("bottom", slice(2 * h // 3, h))):
        d = (li[sl].mean() / lr[sl].mean() - 1.0) * 100.0
        ok = ok and abs(d) <= band_gate
        parts.append(f"{name} {d:+.0f}%")
    print(f"{label:<28} mean {mean_d:+.1f}%  " + "  ".join(parts) + f"   {'PASS' if ok else 'FAIL'}")
    record_metric({"row": label, "image": str(image), "reference": str(reference),
                    "mean_pct": round(float(mean_d), 2), "bands": parts,
                    "domain":"linear HDR luminance", "band_gate_pct": band_gate, "ok": bool(ok)}, [image])
    return ok


views_ok = True
# These two gates used to be +/-20% and +/-30% because their 512-spp references were noise-limited and the
# "dark corridor" view was dominated by a reference-only environment term. After the reference was
# regenerated at 1024 spp, the environment gate was shared and the direct lane's Smith term was made exact,
# both views read -5.5% and -0.6%, so the gates are tightened to +/-12% and actually catch drift now.
views_ok &= view_row("Sponza balcony (top-down)", out / "view_balcony.pfm", ref_balcony, 12.0)
views_ok &= view_row("Sponza dark corridor", out / "view_dark.pfm", ref_dark, 12.0)

if not views_ok:
    FAILED.append("extra fixed views (task 3 bullet 2)")
import json as _json
(run_dir / "metrics.json").write_text(_json.dumps(
    {"rows": METRICS, "failed": FAILED,
     "status": "FAIL" if FAILED else "PASS"}, indent=2, default=float, allow_nan=False))
if FAILED:
    print(f"REGRESSION FAILED: {', '.join(FAILED)}")
    status_path.write_text("FAIL " + ",".join(FAILED))
else:
    print("all effect gates PASS")
    status_path.write_text("PASS")
PY
METRICS_RC=$?
cat "$RUN_DIR/metrics.log"
if [ "$METRICS_RC" -ne 0 ]; then
  cp "$OUT/"*.pfm "$RUN_DIR/failures/" || fail 2 "cannot preserve frames after metric input/calculation failure"
  fail 2 "metric input/calculation failed (see $RUN_DIR/metrics.log)"
fi

echo
PHASE=default-startup
echo "== scene load (default startup path) =="
# Guard against a broken *asset*: the editor path rejects a glTF whose image URIs escape the document
# directory ("external URI escapes the document directory"), which leaves the interactive viewport black
# while every automation row above still passes (automation loads the scene through a different hook).
# This happened once: a tool rewrote sponza.gltf's URIs to ../../../../resources/... and the startup view
# went black. Forty seconds of the plain startup is enough to see it decode and render.
STARTUP_LOG="$RUN_DIR/startup.log"
printf 'startup\ttimeout 45 %s --backend=metal --hidden-window (plain editor startup, no reference image)\n' "$DEMO" >> "$RUN_DIR/captures.txt"
timeout 45 "$DEMO" --backend=metal --hidden-window >"$STARTUP_LOG" 2>&1
STARTUP_RC=$?
URI_ESCAPES=$(grep -ci "external URI escapes" "$STARTUP_LOG" || true)
SCENE_DECODED=$(grep -ciE "packed .* meshes|GPU smoke: first frame rendered" "$STARTUP_LOG" || true)
if [ "$STARTUP_RC" -ne 0 ] && [ "$STARTUP_RC" -ne 124 ]; then
  echo "scene load:       FAIL (app exit $STARTUP_RC; see $STARTUP_LOG)"
  FAILED_SCENE=1
elif [ "$URI_ESCAPES" -ne 0 ]; then
  echo "scene load:       FAIL ($URI_ESCAPES editor URI errors; see $STARTUP_LOG)"
  FAILED_SCENE=1
elif [ "$SCENE_DECODED" -eq 0 ]; then
  echo "scene load:       FAIL (no scene decode / first frame in 45 s; see $STARTUP_LOG)"
  FAILED_SCENE=1
else
  echo "scene load:       PASS (no URI escapes, scene decoded, first frame rendered)"
  FAILED_SCENE=0
fi

echo
PHASE=external-gates
echo "== gates =="
printf "furnace:          "
bash tools/run_rtgi_furnace.sh all > "$RUN_DIR/furnace.log" 2>&1
FURNACE_RC=$?
FURNACE_PASS=$(grep -c "=> PASS" "$RUN_DIR/furnace.log" || true)
echo "$FURNACE_PASS"
for mode in miss hit hitgray normal refwhite reftinted; do
  if [ -f "/tmp/rtgi_furnace_$mode.log" ]; then
    cp "/tmp/rtgi_furnace_$mode.log" "$RUN_DIR/logs/furnace-$mode.log" || fail 2 "cannot archive furnace log $mode"
  fi
done
printf "contract:         "
RTF_BIN="$RUN_DIR/rtf_test"
if c++ -std=c++20 -I. -Ithird_party tests/render/rt_framework_contract_test.cpp \
     render/rt/RTFeature.cpp render/rt/RTPipeline.cpp render/rt/intro/IntroStepPresets.cpp \
     render/rt/intro/IntroHybridPipeline.cpp render/rt/intro/IntroLightPreparer.cpp \
     render/rt/intro/ReferencePathTracer.cpp render/rt/intro/ReferenceConstants.cpp \
     -o "$RTF_BIN" 2>"$RUN_DIR/rtf_build.log"; then
  "$RTF_BIN" > "$RUN_DIR/contract.log" 2>&1
  CONTRACT_RC=$?
  tail -1 "$RUN_DIR/contract.log"
else
  echo "BUILD FAILED (see $RUN_DIR/rtf_build.log)"
  CONTRACT_RC=1
fi
python3 tools/check_rhi_boundary.py --root . > "$RUN_DIR/boundary.log" 2>&1
BOUNDARY_RC=$?
BOUNDARY_PASS=$(grep -c "^PASS" "$RUN_DIR/boundary.log" || true)
printf "rhi boundary:     %s/3\n" "$BOUNDARY_PASS"

RC=0
if [ ! -f "$STATUS" ]; then echo "VERDICT: FAIL (no status file; capture or reference failure)"; RC=2; fi
if [ -f "$STATUS" ] && ! grep -q "^PASS" "$STATUS"; then RC=1; fi
[ "$FURNACE_PASS" -ne 4 ] && { echo "GATE: furnace expected 4 PASS, got $FURNACE_PASS"; RC=1; }
[ "$FURNACE_RC" -ne 0 ] && RC=1
[ "$CONTRACT_RC" -ne 0 ] && RC=1
[ "$BOUNDARY_PASS" -ne 3 ] && RC=1
[ "$BOUNDARY_RC" -ne 0 ] && RC=1
[ "${FAILED_SCENE:-1}" -ne 0 ] && RC=1

PHASE=complete
# EXIT finalization appends gate results to the metrics without replacing any measured row.
exit "$RC"
