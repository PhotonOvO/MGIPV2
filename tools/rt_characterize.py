#!/usr/bin/env python3
"""Characterise the hybrid RT pipeline output (feature 001-hybrid-rt-gi, task T002).

Produces the metric vector used by every phase gate in `plan.md` and every success criterion in
`spec.md`, so a refactor phase can be judged numerically instead of by eye.

Metrics per frame (computed on the centre 50% crop, matching the earlier investigation so old
numbers stay comparable):

    mean        average linear-perceptual luma of the crop
    p50 / p95   50th / 95th percentile luma
    near_black  fraction of pixels below --black-threshold (default 0.02)
    blotch      std-dev of (luma - gaussian_blur(luma, r=--blotch-radius)); low-frequency
                irregularity proxy
    mean_chroma mean of (max-min)/max over visible pixels  -> colour-bleeding retention (SC-010)
    tinted_pct  fraction of visible pixels with chroma > 0.15

Telemetry keys read from `--metrics-output` when the build emits them. Absent keys are reported as
`null` rather than failing the run (task T003), because the diagnostics contract lands in a later
phase.

Usage:
    python3 tools/rt_characterize.py --views reference --out /tmp/rt_char/P0
    python3 tools/rt_characterize.py --views cloister_interior --modes hybrid fallback --out ...
    python3 tools/rt_characterize.py --skip-run --frames /tmp/x/*.png   # measure only

Exit code is 0 unless a requested view is unavailable or a frame is missing.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageFilter

# Reference views. Only views that exist as automation modes in `app/MinimalLatestApp.h` are
# runnable today; the rest are declared so the gap is visible instead of silently forgotten.
VIEWS: dict[str, dict] = {
    "cloister_interior": {
        "automation": "rt-sponza-cloister",
        "available": True,
        "purpose": "US1/US2: enclosed interior, no direct sun — the primary defect view",
    },
    "cloister_atrium": {
        "automation": None,
        "available": False,
        "purpose": "US2: open atrium — checks the transport fix did not over-brighten open space",
    },
    "reflection_view": {
        "automation": None,
        "available": False,
        "purpose": "US4: low-roughness surfaces — checks reflections are actually traced",
    },
    "occlusion_view": {
        "automation": None,
        "available": False,
        "purpose": "US4: contact shadows and RT AO",
    },
}

MODES: dict[str, list[str]] = {
    "hybrid": ["--rtgi"],
    "fallback": [],
    "rtdirect": ["--rt-direct"],
}

# Keys we expect from the diagnostics contract; absent -> null, never an error.
TELEMETRY_KEYS = [
    "propagation.hit_rate",
    "gi.terminal_zero_fraction",
    "reflection.active_tiles",
    "reflection.traced_surfaces",
    "descriptor_allocations",
    "stable_recording_budget_met",
]


def luma(path: Path) -> np.ndarray:
    a = np.asarray(Image.open(path).convert("RGB")).astype(np.float32) / 255.0
    return a


def metrics(path: Path, black_threshold: float, blotch_radius: int) -> dict:
    rgb = luma(path)
    h, w, _ = rgb.shape
    crop = rgb[h // 4 : 3 * h // 4, w // 4 : 3 * w // 4]
    l = 0.2126 * crop[..., 0] + 0.7152 * crop[..., 1] + 0.0722 * crop[..., 2]

    smooth = np.asarray(
        Image.fromarray((l * 255).astype(np.uint8)).filter(ImageFilter.GaussianBlur(blotch_radius))
    ).astype(np.float32) / 255.0

    mx = crop.max(axis=2)
    mn = crop.min(axis=2)
    visible = mx > 0.02
    chroma = np.where(visible, (mx - mn) / np.maximum(mx, 1e-4), 0.0)

    return {
        "mean": float(crop.mean()),
        "p50": float(np.percentile(l, 50)),
        "p95": float(np.percentile(l, 95)),
        "near_black_pct": float((l < black_threshold).mean() * 100.0),
        "blotch": float((l - smooth).std()),
        "mean_chroma": float(chroma[visible].mean()) if visible.any() else 0.0,
        "tinted_pct": float((chroma[visible] > 0.15).mean() * 100.0) if visible.any() else 0.0,
    }


def zero_stats(path: Path) -> dict:
    """Exact-zero fraction of a debug capture. A pixel that is exactly 0 in the pre-denoise trace
    output received no transport at all; a pixel that is 0 only after reconstruction was invented
    by the filter."""
    rgb = np.asarray(Image.open(path).convert("RGB")).astype(np.float32) / 255.0
    l = 0.2126 * rgb[..., 0] + 0.7152 * rgb[..., 1] + 0.0722 * rgb[..., 2]
    return {"zero_pct": float((l < 1.0 / 255.0).mean() * 100.0), "mean": float(l.mean())}


def read_telemetry(path: Path | None) -> dict:
    out = {k: None for k in TELEMETRY_KEYS}
    if path is None or not path.exists():
        return out
    try:
        data = json.loads(path.read_text())
    except (OSError, json.JSONDecodeError):
        return out
    flat: dict[str, object] = {}

    def walk(node, prefix=""):
        if isinstance(node, dict):
            for k, v in node.items():
                walk(v, f"{prefix}{k}.")
        else:
            flat[prefix[:-1]] = node

    walk(data)
    for k in TELEMETRY_KEYS:
        if k in flat:
            out[k] = flat[k]
        else:
            short = k.split(".")[-1]
            for fk, fv in flat.items():
                if fk.endswith(short):
                    out[k] = fv
                    break
    return out


def run_view(demo: str, automation: str, mode: str, out_png: Path, metrics_json: Path,
             warmup: int, motion: int, hold: int, extra: list[str]) -> None:
    cmd = [
        demo, "--backend=metal", f"--automation={automation}", "--no-ui", "--auto-exit",
        f"--warmup-frames={warmup}", f"--motion-frames={motion}", f"--hold-frames={hold}",
        f"--dump-frame={out_png}", f"--metrics-output={metrics_json}",
        *MODES[mode], *extra,
    ]
    print("  $ " + " ".join(cmd))
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--views", nargs="+", default=["reference"])
    ap.add_argument("--modes", nargs="+", default=["hybrid"], choices=sorted(MODES))
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--demo", default="build-macos-xcode26/Debug/Demo")
    ap.add_argument("--phase", default="")
    ap.add_argument("--warmup", type=int, default=24)
    ap.add_argument("--motion", type=int, default=2)
    ap.add_argument("--hold", type=int, default=150)   # convergence: 60 was inside the noise
    ap.add_argument("--runs", type=int, default=3)     # median over runs; a single run is not a measurement
    ap.add_argument("--black-threshold", type=float, default=0.02)
    ap.add_argument("--blotch-radius", type=int, default=12)
    ap.add_argument("--skip-run", action="store_true")
    ap.add_argument("--raw-gi", action="store_true",
                    help="also capture MGIP_RTGI_DEBUG=1 (pre-denoise trace output) and report the "
                         "exactly-zero fraction, so darkness can be attributed to the trace or to "
                         "the reconstruction")
    ap.add_argument("--frames", nargs="*", default=[])
    ap.add_argument("--extra", nargs="*", default=[])
    a = ap.parse_args(argv)

    a.out.mkdir(parents=True, exist_ok=True)
    selected = list(VIEWS) if a.views == ["reference"] else a.views
    rows: list[dict] = []
    missing: list[str] = []

    for name in selected:
        if name not in VIEWS:
            print(f"ERROR: unknown view '{name}'", file=sys.stderr)
            return 2
        view = VIEWS[name]
        if not view["available"] and not a.skip_run:
            print(f"SKIP {name}: no automation mode exists yet ({view['purpose']})")
            missing.append(name)
            continue
        for mode in a.modes:
            stem = f"{name}_{mode}"
            png = a.out / f"{stem}.png"
            tjson = a.out / f"{stem}_metrics.json"
            if not a.skip_run:
                run_view(a.demo, view["automation"], mode, png, tjson,
                         a.warmup, a.motion, a.hold, a.extra)
            if not png.exists():
                print(f"ERROR: frame missing: {png}", file=sys.stderr)
                return 1
            samples = [metrics(png, a.black_threshold, a.blotch_radius)]
            for _ in range(max(a.runs, 1) - 1):
                if not a.skip_run:
                    run_view(a.demo, view["automation"], mode, png, tjson,
                             a.warmup, a.motion, a.hold, a.extra)
                samples.append(metrics(png, a.black_threshold, a.blotch_radius))
            row = {"view": name, "mode": mode, "phase": a.phase, "frame": str(png),
                   "runs": len(samples)}
            for key in samples[0]:
                values = np.array([s[key] for s in samples], dtype=np.float64)
                row[key] = float(np.median(values))
                row[f"{key}_sigma"] = float(values.std())
            row["telemetry"] = read_telemetry(tjson if tjson.exists() else None)
            if a.raw_gi:
                raw_png = a.out / f"{stem}_rawgi.png"
                os.environ["MGIP_RTGI_DEBUG"] = "1"
                try:
                    run_view(a.demo, view["automation"], mode, raw_png, tjson,
                             a.warmup, a.motion, a.hold, a.extra)
                finally:
                    os.environ.pop("MGIP_RTGI_DEBUG", None)
                row["raw_gi"] = zero_stats(raw_png)
            rows.append(row)

    for f in a.frames:
        p = Path(f)
        row = {"view": p.stem, "mode": "measured", "phase": a.phase, "frame": str(p)}
        row.update(metrics(p, a.black_threshold, a.blotch_radius))
        row["telemetry"] = {k: None for k in TELEMETRY_KEYS}
        rows.append(row)

    if not rows:
        print("ERROR: nothing measured", file=sys.stderr)
        return 1

    header = (f"{'view':22} {'mode':9} {'mean':>7} {'p50':>7} {'p95':>7} {'blk%':>6} {'blotch':>7} "
              f"{'chroma':>7} {'tint%':>6} {'sig_blk':>7} {'sig_p50':>7}")
    print("\n" + header)
    print("-" * len(header))
    for r in rows:
        print(f"{r['view']:22} {r['mode']:9} {r['mean']:7.4f} {r['p50']:7.4f} {r['p95']:7.3f} "
              f"{r['near_black_pct']:6.1f} {r['blotch']:7.4f} {r['mean_chroma']:7.4f} {r['tinted_pct']:6.1f} "
              f"{r['near_black_pct_sigma']:5.1f} {r['p50_sigma']:6.4f}")
    for r in rows:
        if "raw_gi" in r:
            print(f"  raw-GI trace output: zero={r['raw_gi']['zero_pct']:.2f}% "
                  f"mean={r['raw_gi']['mean']:.4f}  (pre-denoise; zero here means no transport)")
    if missing:
        print(f"\nUNAVAILABLE VIEWS: {', '.join(missing)} "
              f"(no automation mode in app/MinimalLatestApp.h — reported, not invented)")

    payload = {"phase": a.phase, "rows": rows, "unavailable_views": missing}
    out_json = a.out / "characterization.json"
    out_json.write_text(json.dumps(payload, indent=2))
    print(f"\nwrote {out_json}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
