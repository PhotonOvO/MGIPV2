#!/usr/bin/env python3
"""Locate hard luma steps (the "impossible shadow" signature) in an RTGI dump.

Motivation: an artefact that ignores bounce count, ray length, the radiance cache and the
environment visibility fix is not transport - it is a *step* in the reconstructed signal. This
tool measures the step directly so the discussion does not depend on looking at the picture.

Usage:
    python3 tools/rtgi_edge_report.py <image.png> [more.png ...]
    python3 tools/rtgi_edge_report.py --box 1020 444 1320 629 <image.png>   # restrict to a region

Output: the strongest step edges, clustered, with the two luminance levels on each side.
"""
from __future__ import annotations

import argparse
import sys

import numpy as np
from PIL import Image


def luma(path: str) -> np.ndarray:
    a = np.asarray(Image.open(path).convert("RGB")).astype(np.float32) / 255.0
    return 0.2126 * a[..., 0] + 0.7152 * a[..., 1] + 0.0722 * a[..., 2]


def step_map(l: np.ndarray, r: int = 4) -> np.ndarray:
    """max over 4 directions of |luma(neighbour at +-r) - luma|: a true step, not a gradient."""
    p = np.pad(l, r, mode="edge")
    h, w = l.shape
    out = np.zeros_like(l)
    for dy, dx in ((0, r), (0, -r), (r, 0), (-r, 0)):
        out = np.maximum(out, np.abs(p[r + dy:r + dy + h, r + dx:r + dx + w] - l))
    return out


def clusters(mask: np.ndarray, cell: int = 24, top: int = 6):
    h, w = mask.shape
    gy, gx = h // cell, w // cell
    counts = mask[: gy * cell, : gx * cell].reshape(gy, cell, gx, cell).sum(axis=(1, 3))
    order = np.argsort(counts.ravel())[::-1][:top]
    out = []
    for idx in order:
        if counts.ravel()[idx] == 0:
            continue
        cy, cx = divmod(int(idx), gx)
        out.append((int(counts[cy, cx]), cx * cell, cy * cell, cell))
    return out


def report(path: str, box: tuple[int, int, int, int] | None, thresh: float) -> None:
    l = luma(path)
    if box is not None:
        x0, y0, x1, y1 = box
        l = l[y0:y1, x0:x1]
    s = step_map(l)
    m = s > thresh
    print(f"== {path}")
    print(f"   size={l.shape[1]}x{l.shape[0]}  luma mean={l.mean():.4f}  step>{thresh}: {100*m.mean():.2f}%")
    if not m.any():
        print("   no hard steps found")
        return
    for count, x, y, cell in clusters(m):
        sl = s[y:y + cell, x:x + cell]
        iy, ix = np.unravel_index(int(np.argmax(sl)), sl.shape)
        yy, xx = (y + iy, x + ix) if box is None else (y + iy + box[1], x + ix + box[0])
        lo = float(l[y:y + cell, x:x + cell].min())
        hi = float(l[y:y + cell, x:x + cell].max())
        print(f"   cluster n={count:5d} bbox=({x},{y})+{cell}  peak step={sl.max():.4f} at ({xx},{yy})"
              f"  range=[{lo:.4f},{hi:.4f}]")


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("images", nargs="+")
    ap.add_argument("--box", nargs=4, type=int, metavar=("X0", "Y0", "X1", "Y1"))
    ap.add_argument("--thresh", type=float, default=0.05)
    a = ap.parse_args(argv)
    box = tuple(a.box) if a.box else None
    for p in a.images:
        report(p, box, a.thresh)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
