#!/usr/bin/env python3
"""Compare an MGIF hybrid-RT frame against the Cycles reference rendered with identical lighting.

Feature 001-hybrid-rt-gi, tasks T037/T038 (pulled ahead of Phase 2 because SC-001/002/003/010 are
unverifiable without it).

Both inputs go through the SAME display transform before anything is measured, so the tone mapper is
never a variable:

    linear -> ACES(Narkowicz) -> gamma 2.2

`ACES` and the gamma exponent are copied verbatim from `shaders/shader.light.slang:991 toneMapACES`.
The Cycles reference is 16-bit PNG written with the `Standard` view transform, so it is decoded back
to linear with the exact sRGB EOTF inverse; the engine's own gamma 2.2 is then applied as part of the
shared display transform.

Usage:
    python3 tools/rt_compare_reference.py \
        --reference /tmp/rt_ref/sponza_cloister.png \
        --test /tmp/rt_char/P0/cloister_interior_hybrid.png \
        --out /tmp/rt_ref/compare

Exit code 0 = all applicable criteria met, 1 = a criterion failed, 2 = inputs unusable.
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np
from PIL import Image

# Verbatim from shaders/shader.light.slang:991
ACES_A, ACES_B, ACES_C, ACES_D, ACES_E = 2.51, 0.03, 2.43, 0.59, 0.14
GAMMA = 1.0 / 2.2


def srgb_to_linear(x: np.ndarray) -> np.ndarray:
    return np.where(x <= 0.04045, x / 12.92, ((x + 0.055) / 1.055) ** 2.4)


def engine_display(linear: np.ndarray) -> np.ndarray:
    """Engine display transform: ACES fit + gamma 2.2, applied on linear light."""
    c = np.clip(linear, 0.0, None)
    c = np.clip(c * (ACES_A * c + ACES_B) / (c * (ACES_C * c + ACES_D) + ACES_E), 0.0, 1.0)
    return c ** GAMMA


def load_rgb16(path: Path) -> np.ndarray:
    img = Image.open(path)
    arr = np.asarray(img).astype(np.float32)
    if img.mode in ("I;16", "I;16B", "I"):
        arr = arr / 65535.0
    else:
        arr = arr / 255.0
    if arr.ndim == 2:
        arr = np.stack([arr] * 3, axis=-1)
    return arr[..., :3]


def load_pfm(path: Path) -> np.ndarray:
    """Linear-light PFM (PF, little endian). Rows are stored bottom-up; flipped on read so the image
    matches the PNG orientation."""
    with open(path, "rb") as fh:
        magic = fh.readline().strip()
        if magic != b"PF":
            raise ValueError(f"{path}: not a colour PFM")
        w, h = (int(v) for v in fh.readline().split())
        scale = float(fh.readline())
        if scale >= 0:
            raise ValueError(f"{path}: big-endian PFM not supported")
        data = np.frombuffer(fh.read(w * h * 3 * 4), dtype="<f4").reshape(h, w, 3)
    return data[::-1]


def luma(rgb: np.ndarray) -> np.ndarray:
    return 0.2126 * rgb[..., 0] + 0.7152 * rgb[..., 1] + 0.0722 * rgb[..., 2]


def stats(rgb: np.ndarray, black: float) -> dict:
    l = luma(rgb)
    return {"mean": float(rgb.mean()), "p50": float(np.percentile(l, 50)),
            "p95": float(np.percentile(l, 95)), "near_black_pct": float((l < black).mean() * 100.0)}


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--reference", type=Path, required=True)
    ap.add_argument("--test", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--black", type=float, default=0.02)
    ap.add_argument("--labels", nargs=2, default=["cycles", "mgif"])
    ap.add_argument("--reference-manifest", type=Path, default=None)
    ap.add_argument("--test-manifest", type=Path, default=None)
    a = ap.parse_args(argv)

    for p in (a.reference, a.test):
        if not p.exists():
            print(f"ERROR: missing input {p}", file=sys.stderr)
            return 2

    # Illumination-contract guard: a reference produced for a different camera / sun / HDRI must not
    # be compared, because the delta would be attributed to the renderer instead of to the change.
    if a.reference_manifest and a.reference_manifest.exists():
        ref_contract = json.loads(a.reference_manifest.read_text())
        print(f"reference contract: {ref_contract.get('contract_hash')} "
              f"cam={ref_contract.get('cam_pos')} yaw={ref_contract.get('cam_yaw')} "
              f"pitch={ref_contract.get('cam_pitch')} fov={ref_contract.get('fov_y')} "
              f"bounces={ref_contract.get('diffuse_bounces')}")
        if a.test_manifest and a.test_manifest.exists():
            test_contract = json.loads(a.test_manifest.read_text())
            differing = [k for k in test_contract
                         if k != "contract_hash" and k in ref_contract
                         and test_contract[k] != ref_contract[k]]
            if differing:
                print("ERROR: illumination contracts disagree, refusing to compare:", file=sys.stderr)
                for k in differing:
                    print(f"  {k}: reference={ref_contract[k]!r} test={test_contract[k]!r}",
                          file=sys.stderr)
                return 2

    linear_mode = a.reference.suffix.lower() == ".pfm" and a.test.suffix.lower() == ".pfm"
    if linear_mode:
        # Both sides are linear light: the same display transform is applied to both, so no tone
        # curve asymmetry can be mistaken for a lighting difference.
        ref_display = engine_display(load_pfm(a.reference))
        test_display = engine_display(load_pfm(a.test))
        print("mode: linear (PFM) - identical display transform applied to both sides")
    else:
        ref_display = engine_display(srgb_to_linear(load_rgb16(a.reference)))
        test_display = load_rgb16(a.test)      # already display-referred (engine tonemapped it)

    if ref_display.shape != test_display.shape:
        print(f"ERROR: resolution mismatch {ref_display.shape} vs {test_display.shape}; "
              f"the comparison requires identical camera and resolution", file=sys.stderr)
        return 2

    a.out.mkdir(parents=True, exist_ok=True)
    s_ref, s_test = stats(ref_display, a.black), stats(test_display, a.black)

    l_ref, l_test = luma(ref_display), luma(test_display)
    log_ratio = np.log2((l_test + 1e-3) / (l_ref + 1e-3))

    # Where does the difference live? Split the frame into a 12x8 grid and report the worst cells.
    h, w = l_ref.shape
    gy, gx = 8, 12
    cells = log_ratio[: gy * (h // gy), : gx * (w // gx)].reshape(gy, h // gy, gx, w // gx).mean(axis=(1, 3))
    worst = sorted(
        ({"cell": [int(x), int(y)], "log2_ratio": round(float(cells[y, x]), 3),
          "px": [int(x * w / gx), int(y * h / gy)]}
         for y in range(gy) for x in range(gx)),
        key=lambda d: -abs(d["log2_ratio"]),
    )[:6]

    diff = np.abs(test_display - ref_display).mean(axis=2)
    Image.fromarray((np.clip(diff * 8.0, 0, 1) * 255).astype(np.uint8)).save(a.out / "diff_x8.png")
    Image.fromarray((np.clip((log_ratio + 2.0) / 4.0, 0, 1) * 255).astype(np.uint8)).save(
        a.out / "log2_ratio.png")

    checks = {
        "SC-001 median within +/-20%": abs(s_test["p50"] - s_ref["p50"]) / max(s_ref["p50"], 1e-6) <= 0.20,
        "SC-002 near-black <= reference + 2pp": s_test["near_black_pct"] <= s_ref["near_black_pct"] + 2.0,
    }

    report = {"reference": str(a.reference), "test": str(a.test),
              "stats": {a.labels[0]: s_ref, a.labels[1]: s_test},
              "log2_ratio_p50": float(np.percentile(log_ratio, 50)),
              "worst_cells": worst, "checks": checks}

    print(f"\n{'metric':18} {a.labels[0]:>10} {a.labels[1]:>10}   verdict")
    for k in ("mean", "p50", "p95", "near_black_pct"):
        print(f"{k:18} {s_ref[k]:10.4f} {s_test[k]:10.4f}")
    print(f"\nlog2(mgif/cycles) p50 = {report['log2_ratio_p50']:+.3f}")
    print("\nlargest deficits (mgif darker than cycles):")
    for c in [c for c in worst if c["log2_ratio"] < 0][:4]:
        print(f"  cell {c['cell']} at px {c['px']}: {c['log2_ratio']:+.2f} log2 "
              f"({2 ** c['log2_ratio']:.2f}x)")
    print("\nlargest excess (mgif brighter than cycles):")
    for c in [c for c in worst if c["log2_ratio"] > 0][:4]:
        print(f"  cell {c['cell']} at px {c['px']}: {c['log2_ratio']:+.2f} log2 "
              f"({2 ** c['log2_ratio']:.2f}x)")

    print()
    for k, v in checks.items():
        print(f"{'PASS' if v else 'FAIL'}  {k}")

    (a.out / "compare.json").write_text(json.dumps(report, indent=2))
    print(f"\nwrote {a.out / 'compare.json'}, {a.out / 'diff_x8.png'}, {a.out / 'log2_ratio.png'}")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
