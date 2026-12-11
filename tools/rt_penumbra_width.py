#!/usr/bin/env python3
"""Measure shadow-edge (penumbra) width in a rendered frame.

Why: the review of feature 002 found the same atrium floor shadow edge reading 1.6 px in the PT
reference and 25.1 px in Step 8. Those two numbers mix three things - the sun's angular size, the
direct-light shadow test, and the denoiser - and a single number cannot attribute them. This tool
measures the transition width only, so each of those can be isolated by re-running with one factor
changed:

  * sun radius 0 vs the configured radius (MGIP_SUN_RADIUS) tells how much of the width is the light
    source;
  * denoise on vs off (MGIP_RTGI_TEMPORAL=0 MGIP_RTGI_SPATIAL=0) tells how much is the filter;
  * PT vs Step 8 at the same radius tells what is left.

Method: for every row in a band, find the strongest monotone luminance transition, then report the
distance between the 10% and 90% crossings of that transition, in pixels. The median over rows is the
edge width; rows without a clean transition are rejected (gradient sign flips, or the 10/90 levels
landing outside the scan window).

Usage:
  python3 tools/rt_penumbra_width.py --image a.pfm [--image b.pfm ...] \
      [--x 900 1500] [--y 700 1000] [--label "PT 0deg"] ...
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from rt_step_parity import load_pfm  # noqa: E402


def luma(rgb: np.ndarray) -> np.ndarray:
    return rgb[..., 0] * 0.2126 + rgb[..., 1] * 0.7152 + rgb[..., 2] * 0.0722


def edge_width(row: np.ndarray, min_contrast: float) -> float | None:
    """10%-90% width of the strongest dark->bright transition in one scanline."""
    n = row.size
    if n < 8:
        return None
    smooth = np.convolve(row, np.ones(3) / 3.0, mode="same")[2:-2]
    lo, hi = float(smooth.min()), float(smooth.max())
    if hi - lo < min_contrast:
        return None
    l10 = lo + 0.10 * (hi - lo)
    l90 = lo + 0.90 * (hi - lo)
    # Walk from the darkest sample toward the brighter side and take the first 10% / 90% crossings,
    # so a row containing two edges (e.g. a bright strip) does not average them together.
    start = int(np.argmin(smooth))
    rising = smooth[start:]
    x10 = x90 = None
    for i in range(rising.size):
        if x10 is None and rising[i] >= l10:
            x10 = i
        if rising[i] >= l90:
            x90 = i
            break
    if x10 is None or x90 is None:
        # try the mirrored direction
        falling = smooth[:start + 1][::-1]
        x10 = x90 = None
        for i in range(falling.size):
            if x10 is None and falling[i] >= l10:
                x10 = i
            if falling[i] >= l90:
                x90 = i
                break
        if x10 is None or x90 is None:
            return None
    return float(x90 - x10)


def measure(path: Path, x0: int, x1: int, y0: int, y1: int, min_contrast: float) -> dict:
    img = load_pfm(str(path))
    l = luma(img)[y0:y1, x0:x1]
    widths = []
    for r in range(l.shape[0]):
        w = edge_width(l[r], min_contrast)
        if w is not None and 0.0 < w <= 0.5 * l.shape[1]:
            widths.append(w)
    if not widths:
        return {"rows": 0, "median": float("nan"), "p10": float("nan"), "p90": float("nan")}
    w = np.array(widths)
    return {
        "rows": int(w.size),
        "median": float(np.median(w)),
        "p10": float(np.percentile(w, 10)),
        "p90": float(np.percentile(w, 90)),
    }


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", type=Path, action="append", required=True)
    ap.add_argument("--label", action="append", default=None)
    ap.add_argument("--x", nargs=2, type=int, default=[900, 1500])
    ap.add_argument("--y", nargs=2, type=int, default=[700, 1000])
    ap.add_argument("--min-contrast", type=float, default=0.004,
                    help="minimum dark->bright span (linear luma) for a row to count as an edge")
    args = ap.parse_args()

    labels = args.label or [p.stem for p in args.image]
    if len(labels) != len(args.image):
        ap.error("--label must be repeated once per --image")

    print("shadow edge width (10%%-90%% of the strongest transition), window x=[%d,%d) y=[%d,%d)"
          % (args.x[0], args.x[1], args.y[0], args.y[1]))
    print("%-26s %6s %8s %8s %8s" % ("image", "rows", "median", "p10", "p90"))
    for label, path in zip(labels, args.image):
        m = measure(path, args.x[0], args.x[1], args.y[0], args.y[1], args.min_contrast)
        print("%-26s %6d %8.2f %8.2f %8.2f"
              % (label, m["rows"], m["median"], m["p10"], m["p90"]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
