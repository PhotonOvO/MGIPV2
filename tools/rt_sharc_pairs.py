#!/usr/bin/env python3
"""Summarize the linear, pre-denoiser samples exported by the SHaRC Pairs debug view."""

import argparse
from pathlib import Path

import numpy as np


def luminance(rows, prefix):
    return sum(rows[prefix + channel] * weight
               for channel, weight in zip("RGB", (0.2126, 0.7152, 0.0722)))


def load_grid(path):
    rows = np.atleast_1d(np.genfromtxt(path, delimiter=",", names=True))
    if not len(rows) or len(np.unique(rows["frame"])) != 1:
        raise ValueError(f"{path}: expected one nonempty GPU frame")
    width, height = int(rows["x"].max()) + 1, int(rows["y"].max()) + 1
    if not np.array_equal(rows["y"] * width + rows["x"], np.arange(width * height)):
        raise ValueError(f"{path}: incomplete or unordered probe grid")
    if not all(np.isfinite(rows[name]).all() for name in rows.dtype.names):
        raise ValueError(f"{path}: nonfinite GPU sample")
    return rows


def report(path, baseline):
    grid = load_grid(path)
    hits = grid["bounce"] > 0
    rows = grid[hits]
    if not len(rows):
        raise ValueError(f"{path}: no paired vertices")
    print(f"{path.name}  frame {int(grid['frame'][0])}  pairs {len(rows)}/{len(grid)}")
    cache = luminance(rows, "cache")
    short = luminance(rows, "trace")
    deep = luminance(rows, "deep")
    print("bounce    pairs     cache Y     short Y      deep Y     local Y")
    for bounce in [0, *np.unique(rows["bounce"])]:
        mask = np.ones(len(rows), dtype=bool) if bounce == 0 else rows["bounce"] == bounce
        values = [v[mask].mean() for v in (cache, short, deep, rows["localY"])]
        print(f"{int(bounce) or 'all':>6} {mask.sum():8d}" + "".join(f" {v:11.6f}" for v in values))
    tested = np.count_nonzero(rows["visibility"])
    self_hits = np.count_nonzero(rows["visibility"] == 5)
    other = np.count_nonzero(rows["visibility"] == 3)
    print(f"Emitter segments tested {tested}, legacy self-hits {self_hits}, other false blockers {other}")
    alpha = rows["alpha"]
    expected = rows["previousY"] * (1 - alpha) + rows["frameY"] * alpha
    residual = abs(cache - expected)
    print(f"Resolve deposits median {np.median(rows['deposits']):g}, alpha median {np.median(alpha):.6f}, "
          f"max |cache - blend| {residual.max():.3g}")
    if not np.allclose(cache, expected, rtol=1e-4, atol=1e-6):
        raise ValueError(f"{path}: cached luminance disagrees with the recorded resolve inputs")
    if baseline:
        old = load_grid(baseline)
        # Reject comparisons between different paths, even when screen dimensions match.
        for field in ("frame", "x", "y", "bounce", "worldX", "worldY", "worldZ", "distance"):
            if not np.array_equal(old[field], grid[field]):
                raise ValueError(f"baseline differs in {field}; use matching scene, camera and frame")
        old_cache = luminance(old[hits], "cache")
        print(f"Same-vertex mean cache Y {old_cache.mean():.6f} -> {cache.mean():.6f}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, nargs="+", help="metrics.json.sharc.csv")
    parser.add_argument("--baseline", type=Path, help="optional pre-fix CSV at the identical frame")
    args = parser.parse_args()
    try:
        for capture in args.capture:
            report(capture, args.baseline)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")
