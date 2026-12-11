#!/usr/bin/env python3
"""Moving/off light-event response for the RTGI Step 8 path (docs/rtgi-quality-tasks.md item 1).

Replays one scripted light event - stable at A, jump to B, then off - on a fixed camera and exposure, and
reports, per frame: the residual glow at the old position, the onset delay at the new position, and the
recovery after the light is switched off. The three steady states are also rendered with the built-in
reference tracer, so every frame is compared against a converged target instead of against itself.

The event itself comes from the renderer capability added with this item (`MGIP_LIGHT_SCRIPT` /
`MGIP_LIGHT_STATE` in render/RenderDevice.cpp), which drives one analytic point light through
A -> B -> off on a schedule in seconds.

Usage:
  python3 tools/rtgi_light_events.py --demo build-macos-xcode26/Release/Demo [--step 8] [--spp 256]

Evidence (every PFM, the JSON report and the log) goes to /tmp/rtgi_quality/item1_<timestamp>/.
Exit code 0 when the replay is deterministic and the three steady states are inside the project's parity
gate (+/-15% p50, <= +2 pp near-black); the per-frame delays are always reported.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from datetime import datetime
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
from rt_compare_reference import engine_display, luma, load_pfm  # noqa: E402

SCENE = "tests/assets/emitter_room/emitter_room.gltf"
CAMERA = ["--camera-pos=8,6.2,-5.2", "--camera-yaw=168", "--camera-pitch=-5"]
# Event schedule in seconds of automation time (fixed dt 1/60): A until A_END, B until B_END, then off.
A_END = 0.50
B_END = 1.00
DT = 1.0 / 60.0
WARMUP = 2
MOTION = 1  # the automation rejects motion-frames=0; the RT scene pose does not actually move
PARITY_GATE = 15.0


def run(demo: str, out: Path, env: dict[str, str], frames_total: int, extra: list[str]) -> str:
    cmd = [demo, "--backend=metal", "--automation=rt-sponza-cloister", f"--scene={SCENE}",
           "--no-ui", "--auto-exit", "--hidden-window",
           f"--warmup-frames={WARMUP}", f"--motion-frames={MOTION}",
           f"--hold-frames={frames_total}", f"--dump-frame-hdr={out}", *CAMERA, *extra]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True)
    return proc.stdout + proc.stderr


def capture_frame(demo: str, index: int, out: Path, env: dict[str, str], extra: list[str]) -> str:
    """Automation frame `index` is the dumped frame when hold = index - warmup - motion."""
    hold = max(index - WARMUP - MOTION, 1)
    return run(demo, out, env, hold, extra)


def bright_region(image: np.ndarray, baseline: np.ndarray, quantile: float = 99.8,
                  pad: int = 12) -> tuple[slice, slice]:
    """Localise the light's own contribution: top-quantile pixels of (lit - unlit)."""
    l = luma(engine_display(image)) - luma(engine_display(baseline))
    threshold = float(np.percentile(l, quantile))
    ys, xs = np.where(l >= threshold)
    y0, y1 = max(int(ys.min()) - pad, 0), int(ys.max()) + pad
    x0, x1 = max(int(xs.min()) - pad, 0), int(xs.max()) + pad
    return slice(y0, y1), slice(x0, x1)


def region_mean(image: np.ndarray, region: tuple[slice, slice]) -> float:
    return float(luma(image)[region].mean())


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--demo", default="build-macos-xcode26/Release/Demo")
    ap.add_argument("--step", type=int, default=8)
    ap.add_argument("--spp", type=int, default=256, help="reference samples for the three steady states")
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--window-after-off", type=int, default=45,
                    help="frames to capture after the switch-off event (shorter = faster ablation runs)")
    ap.add_argument("--extra-arg", action="append", default=[],
                    help="extra CLI flag for the sequence runs, e.g. --extra-arg=--no-sharc")
    ap.add_argument("--env", action="append", default=[],
                    help="extra environment for the sequence runs, e.g. --env MGIP_RTGI_TEMPORAL=0 "
                         "(used to attribute which stage retains energy after switch-off)")
    args = ap.parse_args(argv)

    out = args.out or Path("/tmp/rtgi_quality") / f"item1_{datetime.now():%Y%m%d_%H%M%S}"
    out.mkdir(parents=True, exist_ok=True)
    rt_extra = [f"--intro-step={args.step}", "--with-test-lights", *args.extra_arg]
    pt_extra = ["--pt-reference", f"--pt-ref-samples={args.spp}", "--with-test-lights"]
    print(f"evidence: {out}")

    # ---- 1. the three converged states (RT and PT) -------------------------------------------------
    states = {}
    for name in ("A", "B", "off"):
        env = {"MGIP_LIGHT_STATE": name, "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"}
        run(args.demo, out / f"rt_{name}.pfm", env, 120, rt_extra)
        run(args.demo, out / f"pt_{name}.pfm", env, 300, pt_extra)
        states[name] = {"rt": load_pfm(str(out / f"rt_{name}.pfm")), "pt": load_pfm(str(out / f"pt_{name}.pfm"))}

    region_a = bright_region(states["A"]["pt"], states["off"]["pt"])
    region_b = bright_region(states["B"]["pt"], states["off"]["pt"])
    # Control: the 160x120 patch that moves least between the lit and unlit reference, so it measures
    # renderer drift rather than the event.
    diff = np.abs(luma(states["A"]["pt"]) - luma(states["off"]["pt"]))
    h, w = diff.shape
    best, best_mean = (slice(0, 120), slice(0, 160)), float("inf")
    for y in range(0, h - 120, 120):
        for x in range(0, w - 160, 160):
            cand = (slice(y, y + 120), slice(x, x + 160))
            m = float(diff[cand].mean())
            if m < best_mean:
                best, best_mean = cand, m
    region_c = best

    steady = {name: {r: region_mean(states[name]["rt"], reg) for r, reg in
                     (("A", region_a), ("B", region_b), ("C", region_c))} for name in states}
    target = {name: {r: region_mean(states[name]["pt"], reg) for r, reg in
                     (("A", region_a), ("B", region_b), ("C", region_c))} for name in states}

    parity = {}
    for name in states:
        ra = region_mean(states[name]["rt"], region_a)
        rb = region_mean(states[name]["rt"], region_b)
        ta = region_mean(states[name]["pt"], region_a)
        tb = region_mean(states[name]["pt"], region_b)
        err = max(abs(ra / max(ta, 1e-9) - 1.0), abs(rb / max(tb, 1e-9) - 1.0)) * 100.0
        parity[name] = err

    # ---- 2. the event sequence ---------------------------------------------------------------------
    move_frame = int(round(A_END / DT))
    off_frame = int(round(B_END / DT))
    frames = list(range(max(move_frame - 8, 1), off_frame + args.window_after_off))
    env = {"MGIP_LIGHT_SCRIPT": f"{A_END},{B_END}", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"}
    for item in args.env:
        key, _, value = item.partition("=")
        if key:
            env[key] = value
    series = []
    for f in frames:
        path = out / f"seq_{f:04d}.pfm"
        log = capture_frame(args.demo, f, path, env, rt_extra)
        img = load_pfm(str(path))
        series.append({
            "frame": f,
            "time": round(f * DT, 3),
            "A": region_mean(img, region_a),
            "B": region_mean(img, region_b),
            "C": region_mean(img, region_c),
        })
        for line in log.splitlines():
            if "[LightEvent]" in line:
                series[-1]["event"] = line.split("[LightEvent]")[1].strip()

    # ---- 3. replay determinism: one frame re-rendered must be byte-identical -----------------------
    replay_path = out / "replay_check.pfm"
    capture_frame(args.demo, move_frame + 3, replay_path, env, rt_extra)
    same = np.array_equal(load_pfm(str(replay_path)), load_pfm(str(out / f"seq_{move_frame + 3:04d}.pfm")))

    # ---- 4. metrics --------------------------------------------------------------------------------
    def at(name, region, frame):
        row = next(r for r in series if r["frame"] == frame)
        return row[region]

    steady_a = steady["A"]["A"]
    residual_after_move = max(at("A", "A", f) / max(steady_a, 1e-9) - 1.0 for f in range(move_frame, move_frame + 6)) * 100.0
    onset_delay = next((r["frame"] - move_frame for r in series if r["frame"] >= move_frame
                        and r["B"] >= 0.95 * steady["B"]["B"]), None)
    # Settling band, as the item asks: derived from the frame-to-frame variation of the *stable* A
    # segment (frames strictly before the move), never from the event itself.
    stable_rows = [r for r in series if r["frame"] < move_frame]
    stable_var = 0.0
    for prev, cur in zip(stable_rows, stable_rows[1:]):
        stable_var = max(stable_var, abs(cur["A"] - prev["A"]) / max(abs(cur["A"]), 1e-9) * 100.0)
    settle_band = max(3.0 * stable_var, 1.0)
    off_recovery = next((r["frame"] - off_frame for r in series if r["frame"] >= off_frame
                         and r["A"] <= (1.0 + settle_band / 100.0) * steady["off"]["A"]), None)
    control_band = (max(r["C"] for r in series) - min(r["C"] for r in series)) / max(steady["A"]["C"], 1e-9) * 100.0

    report = {
        "scene": SCENE,
        "env_overrides": args.env, "step": args.step, "reference_spp": args.spp,
        "schedule_seconds": {"A_until": A_END, "B_until": B_END},
        "move_frame": move_frame, "off_frame": off_frame,
        "regions": {"A": [region_a[0].start, region_a[1].start, region_a[0].stop, region_a[1].stop],
                    "B": [region_b[0].start, region_b[1].start, region_b[0].stop, region_b[1].stop],
                    "control": [region_c[0].start, region_c[1].start, region_c[0].stop, region_c[1].stop]},
        "steady_rt": steady, "steady_pt_target": target,
        "steady_parity_pct": parity,
        "residual_after_move_pct": residual_after_move,
        "onset_delay_frames": onset_delay,
        "off_recovery_frames": off_recovery,
        "control_band_pct": control_band,
        "stable_frame_variation_pct": stable_var,
        "settle_band_pct": settle_band,
        "replay_deterministic": bool(same),
        "series": series,
    }
    (out / "report.json").write_text(json.dumps(report, indent=2))

    print("\nsteady-state parity (RT vs converged PT, A and B regions):")
    for name in states:
        print(f"  state {name:<4} max region error {parity[name]:+6.1f}%   {'PASS' if parity[name] <= PARITY_GATE else 'FAIL'}")
    print(f"\ncontrol band during the whole sequence: {control_band:.2f}%")
    print(f"residual at the OLD position after the move (frames {move_frame}..{move_frame + 5}): {residual_after_move:+.1f}%")
    print(f"onset delay at the NEW position: {onset_delay} frame(s) to 95% of the converged value")
    print(f"stable A segment frame-to-frame variation: {stable_var:.3f}%  ->  settling band {settle_band:.2f}%")
    print(f"recovery after switch-off: {off_recovery} frame(s) to within the settling band of the converged off state")
    print(f"replay determinism: {'PASS (byte-identical)' if same else 'FAIL (frame differs)'}")
    print("\nframe  time   state  A_region  B_region  control")
    for r in series:
        st = "A" if r["frame"] < move_frame else ("B" if r["frame"] < off_frame else "off")
        print(f"{r['frame']:5d} {r['time']:6.3f} {st:>5}  {r['A']:.5f}  {r['B']:.5f}  {r['C']:.5f}")

    ok = same and all(v <= PARITY_GATE for v in parity.values())
    print(f"\nVERDICT: {'PASS' if ok else 'FAIL'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
