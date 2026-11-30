#!/usr/bin/env python3
"""Repeatable linear-light comparison against an offline reference (feature 001-hybrid-rt-gi).

Runs the demo N times per configuration, dumps linear HDR (PFM), and reports the median and the
standard deviation of the median luminance, so a verdict can be required to exceed its own noise.

Why this exists: three single-run conclusions in this feature had to be retracted because a -20%
result and a -30% result were produced by the same configuration. A verdict that does not clear the
run-to-run spread is not a verdict.

Usage:
    python3 tools/rt_linear_compare.py --reference /tmp/rt_lin/cycles.pfm \
        --runs 5 --hold 240 \
        --case "bounces=2:MGIP_RTGI_BOUNCES=2" --case "bounces=3:MGIP_RTGI_BOUNCES=3"
"""
from __future__ import annotations

import argparse
import os
import shlex
import subprocess
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
from rt_compare_reference import engine_display, luma, load_pfm  # noqa: E402


def run_case(demo: str, out_dir: Path, name: str, env: dict[str, str], runs: int,
             warmup: int, motion: int, hold: int, extra: list[str]) -> tuple[float, float, float, float]:
    p50s, nbs = [], []
    out_dir.mkdir(parents=True, exist_ok=True)
    for i in range(runs):
        pfm = out_dir / f"{name}_{i}.pfm"
        cmd = [demo, "--backend=metal", "--automation=rt-sponza-cloister", "--rtgi",
               "--no-ui", "--auto-exit", f"--warmup-frames={warmup}",
               f"--motion-frames={motion}", f"--hold-frames={hold}", f"--dump-frame-hdr={pfm}",
               *extra]
        subprocess.run(cmd, check=True, env={**os.environ, **env},
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        l = luma(engine_display(load_pfm(pfm)))
        p50s.append(float(np.percentile(l, 50)))
        nbs.append(float((l < 0.02).mean() * 100.0))
    return (float(np.median(p50s)), float(np.std(p50s)),
            float(np.median(nbs)), float(np.std(nbs)))


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--reference", type=Path, required=True)
    ap.add_argument("--case", action="append", required=True,
                    help="name:ENV=VALUE[,ENV=VALUE]")
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--warmup", type=int, default=24)
    ap.add_argument("--motion", type=int, default=2)
    ap.add_argument("--hold", type=int, default=240)
    ap.add_argument("--demo", default="build-macos-xcode26/Debug/Demo")
    ap.add_argument("--extra", default="", help="extra demo flags as one string, e.g. \"--no-ibl\"")
    ap.add_argument("--out", type=Path, default=Path("/tmp/rt_linear"))
    a = ap.parse_args(argv)

    ref = luma(engine_display(load_pfm(a.reference)))
    ref_p50 = float(np.percentile(ref, 50))
    ref_nb = float((ref < 0.02).mean() * 100.0)
    print(f"reference: p50={ref_p50:.4f}  near_black={ref_nb:.2f}%   (runs={a.runs}, hold={a.hold})")
    print(f"{'case':22} {'p50':>8} {'sigma':>8} {'gap':>8} {'2sigma':>8} {'nb%':>6} {'sig_nb':>7}  verdict")

    for spec in a.case:
        name, _, envspec = spec.partition(":")
        env = dict(kv.split("=", 1) for kv in envspec.split(",") if kv)
        p50, s50, nb, snb = run_case(a.demo, a.out, name, env, a.runs, a.warmup, a.motion, a.hold, shlex.split(a.extra))
        gap = (p50 - ref_p50) / ref_p50 * 100.0
        significant = abs(gap) > max(20.0, 2.0 * s50 / ref_p50 * 100.0)
        verdict = ("PASS" if abs(gap) <= 20.0 else
                   ("FAIL" if significant else "INCONCLUSIVE(noise)"))
        print(f"{name:22} {p50:8.4f} {s50:8.4f} {gap:+7.1f}% {2*s50/ref_p50*100:7.1f}% "
              f"{nb:6.2f} {snb:7.2f}  {verdict}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
