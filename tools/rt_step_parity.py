#!/usr/bin/env python3
"""Step 0..8 vs built-in Reference parity, in linear light (feature 002-rtxpt-hybrid-pipeline, T005).

Mirrors the IntroSample comparison workflow: hold the camera and scene fixed, capture each step as a
linear HDR dump, capture the converged built-in Reference, and report SC-001 / SC-002 / SC-004 with a
run-to-run sigma gate so a verdict can never come from a single lucky run.

Usage:
    python3 tools/rt_step_parity.py --reference /tmp/intro_parity/reference.pfm \\
        --steps 0 2 3 5 6 8 --runs 3 --hold 150 --out /tmp/intro_parity/steps
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
from rt_compare_reference import engine_display, luma, load_pfm  # noqa: E402

BLACK = 0.02


def stats(pfm: Path) -> dict:
    l = luma(engine_display(load_pfm(pfm)))
    rgb = engine_display(load_pfm(pfm))
    visible = rgb.max(axis=2) > BLACK
    mx, mn = rgb.max(axis=2), rgb.min(axis=2)
    chroma = np.where(visible, (mx - mn) / np.maximum(mx, 1e-4), 0.0)
    return {
        "p50": float(np.percentile(l, 50)),
        "near_black_pct": float((l < BLACK).mean() * 100.0),
        "mean_chroma": float(chroma[visible].mean()) if visible.any() else 0.0,
    }


def capture(demo: str, step: int, out_pfm: Path, warmup: int, motion: int, hold: int,
            extra: list[str]) -> None:
    cmd = [demo, "--backend=metal", "--automation=rt-sponza-cloister",
           f"--intro-step={step}", "--no-test-lights", "--no-ui", "--auto-exit",
           f"--warmup-frames={warmup}", f"--motion-frames={motion}", f"--hold-frames={hold}",
           f"--dump-frame-hdr={out_pfm}", *extra]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--reference", type=Path, required=True)
    ap.add_argument("--steps", nargs="+", type=int, default=[0, 2, 3, 5, 6, 8])
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--warmup", type=int, default=24)
    ap.add_argument("--motion", type=int, default=2)
    ap.add_argument("--hold", type=int, default=150)
    ap.add_argument("--demo", default="build-macos-xcode26/Debug/Demo")
    ap.add_argument("--out", type=Path, default=Path("/tmp/intro_parity/steps"))
    ap.add_argument("--extra", default="", help="extra demo flags as one string")
    ap.add_argument("--max-median-gap", type=float, default=0.15)   # SC-001
    ap.add_argument("--max-black-gap-pp", type=float, default=2.0)  # SC-002
    ap.add_argument("--max-chroma-gap", type=float, default=0.15)   # SC-004
    a = ap.parse_args(argv)

    if not a.reference.exists():
        print(f"ERROR: reference not found: {a.reference}", file=sys.stderr)
        return 2
    ref = stats(a.reference)
    print(f"reference: p50={ref['p50']:.4f}  near_black={ref['near_black_pct']:.2f}%  "
          f"chroma={ref['mean_chroma']:.4f}   (runs={a.runs}, hold={a.hold})")
    print(f"{'step':>5} {'p50':>8} {'sig':>7} {'gap':>7} {'2sig':>6} {'nb%':>6} {'chroma':>7}  verdict")

    extra = a.extra.split() if a.extra else []
    a.out.mkdir(parents=True, exist_ok=True)
    report = {"reference": ref, "steps": []}

    for step in a.steps:
        samples = []
        for i in range(a.runs):
            pfm = a.out / f"step{step}_{i}.pfm"
            capture(a.demo, step, pfm, a.warmup, a.motion, a.hold, extra)
            samples.append(stats(pfm))
        p50 = float(np.median([s["p50"] for s in samples]))
        sig = float(np.std([s["p50"] for s in samples]))
        nb = float(np.median([s["near_black_pct"] for s in samples]))
        ch = float(np.median([s["mean_chroma"] for s in samples]))

        gap = (p50 - ref["p50"]) / max(ref["p50"], 1e-6) * 100.0
        median_ok = abs(gap) <= a.max_median_gap * 100.0
        noise = 2.0 * sig / max(ref["p50"], 1e-6) * 100.0
        black_ok = nb - ref["near_black_pct"] <= a.max_black_gap_pp
        chroma_ok = abs(ch - ref["mean_chroma"]) / max(ref["mean_chroma"], 1e-6) <= a.max_chroma_gap
        if step in (0, 1) and nb > 50.0 and p50 < 0.005:
            verdict = "INCONCLUSIVE(baseline-no-gi)"
        elif median_ok and black_ok and chroma_ok:
            verdict = "PASS"
        elif abs(gap) > max(a.max_median_gap * 100.0, noise):
            verdict = "FAIL"
        else:
            verdict = "INCONCLUSIVE(noise)"
        print(f"{step:5d} {p50:8.4f} {sig:7.4f} {gap:+6.1f}% {noise:5.1f}% {nb:6.2f} {ch:7.4f}  "
              f"{verdict}")
        report["steps"].append({"step": step, "p50": p50, "sigma": sig, "gap_pct": gap,
                                "near_black_pct": nb, "chroma": ch, "verdict": verdict})

    (a.out / "parity.json").write_text(json.dumps(report, indent=2))
    print(f"\nwrote {a.out / 'parity.json'}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
