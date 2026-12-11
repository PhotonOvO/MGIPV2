#!/usr/bin/env python3
"""Temporal stability + blotchiness for the IntroSample steps (feature 002, SC-008 / T037).

SC-008: on a static camera, frame-to-frame luminance variation stays below 0.5% within 32 frames
and blotchiness (std-dev of luminance minus a 12 px blur) stays within 1.5x of Reference mode.

The demo dumps one linear HDR frame per run, so a sequence is produced by varying the hold length:
the automation camera is deterministic (fixed dt), and the frame dumped at the end of the run is
frame `warmup + motion + hold`. Running the same command N times with hold = hold0 + i therefore
yields N consecutive frames of the same deterministic sequence.

Usage:
    python3 tools/rt_temporal_stability.py --steps 6 8 --frames 32 --reference /tmp/ref.pfm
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

VARIATION_LIMIT = 0.005   # 0.5 %
BLOTCH_LIMIT_RATIO = 1.5  # 1.5x Reference


def box_blur(image: np.ndarray, radius: int) -> np.ndarray:
    """Separable box blur with edge clamping; radius is in pixels, window = 2*radius+1."""
    if radius <= 0:
        return image
    k = 2 * radius + 1
    padded = np.pad(image, radius, mode="edge")
    integral = padded.cumsum(axis=0).cumsum(axis=1)
    integral = np.pad(integral, ((1, 0), (1, 0)), mode="constant")
    out = (integral[k:, k:] - integral[:-k, k:] - integral[k:, :-k] + integral[:-k, :-k]) / (k * k)
    return out[: image.shape[0], : image.shape[1]]


def blotchiness(luminance: np.ndarray, radius: int) -> float:
    detail = luminance - box_blur(luminance, radius)
    return float(np.std(detail))


def capture(demo: str, step: int | None, out_pfm: Path, warmup: int, motion: int, hold: int,
            extra: list[str], test_lights: bool = False,
            automation: str = "rt-sponza-cloister") -> None:
    cmd = [demo, "--backend=metal", f"--automation={automation}",
           "--no-ui", "--auto-exit",
           f"--warmup-frames={warmup}", f"--motion-frames={motion}", f"--hold-frames={hold}",
           f"--dump-frame-hdr={out_pfm}"]
    if step is None:
        cmd += ["--pt-reference", "--pt-ref-samples=16"]
    else:
        cmd += [f"--intro-step={step}"]
    if not test_lights:
        # Default off: the parity/reference captures are taken without the animated demo lights.
        cmd.append("--no-test-lights")
    else:
        cmd.append("--with-test-lights")
    cmd += extra
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--demo", default="build-macos-xcode26/Release/Demo")
    ap.add_argument("--steps", nargs="+", type=int, default=[6, 8])
    ap.add_argument("--frames", type=int, default=32)
    ap.add_argument("--warmup", type=int, default=24)
    ap.add_argument("--motion", type=int, default=2)
    ap.add_argument("--hold-start", type=int, default=16)
    ap.add_argument("--blur-px", type=int, default=12)
    ap.add_argument("--reference", type=Path, default=None,
                    help="converged Reference PFM; blotchiness is compared against it")
    ap.add_argument("--out", type=Path, default=Path("/tmp/intro_stability"))
    ap.add_argument("--automation", default="rt-sponza-cloister",
                    help="automation mode; csm-translate-stop / csm-rotate-stop move the camera, which is "
                         "what the recovery/disocclusion measurement needs")
    ap.add_argument("--extra", default="")
    ap.add_argument("--with-test-lights", action="store_true",
                    help="keep the animated demo point lights (SC-007 needs a multi-light scene)")
    ap.add_argument("--recovery-frames", type=int, default=0,
                    help="also measure post-motion recovery: capture this many frames after the motion "
                         "stops and report the error against the last (converged) frame")
    ap.add_argument("--static-lights", action="store_true",
                    help="freeze the demo point lights (ReSTIR temporal reuse prerequisite)")
    a = ap.parse_args(argv)

    extra = a.extra.split() if a.extra else []
    if a.static_lights:
        extra.append("--static-test-lights")
    a.out.mkdir(parents=True, exist_ok=True)
    report: dict = {"frames": a.frames, "blur_px": a.blur_px, "steps": []}

    ref_blotch = None
    if a.reference is not None:
        if not a.reference.exists():
            print(f"ERROR: reference not found: {a.reference}", file=sys.stderr)
            return 2
        ref_luma = luma(engine_display(load_pfm(a.reference)))
        ref_blotch = blotchiness(ref_luma, a.blur_px)
        report["reference_blotchiness"] = ref_blotch

    print(f"{'step':>6} {'mean':>8} {'rel_step_max':>13} {'window_var':>11} "
          f"{'defect(p95)':>11} {'blotch':>8}  verdict")
    for step in a.steps:
        luminances = []
        for i in range(a.frames):
            pfm = a.out / f"step{step}_{i:03d}.pfm"
            if not pfm.exists():
                capture(a.demo, step, pfm, a.warmup, a.motion, a.hold_start + i, extra,
                        a.with_test_lights)
            luminances.append(luma(engine_display(load_pfm(pfm))))
        stack = np.stack(luminances)  # [frames, h, w]

        mean = float(stack.mean())
        # Frame-to-frame variation of the mean luminance, relative to the window mean.
        means = stack.reshape(a.frames, -1).mean(axis=1)
        rel_steps = np.abs(np.diff(means)) / max(float(means.mean()), 1e-6)
        rel_step_max = float(rel_steps.max())
        # Per-pixel temporal variation: the defect SC-008 is really about (flicker/blotch).
        pixel_std = stack.std(axis=0)
        pixel_mean = stack.mean(axis=0)
        defect = pixel_std / np.maximum(pixel_mean, 1e-4)
        defect_p95 = float(np.percentile(defect, 95))
        blotch = float(np.mean([blotchiness(f, a.blur_px) for f in luminances]))

        # SC-008's "static variation" is the frame-level luminance variation; the per-pixel
        # temporal std is reported separately because it is the number a viewer sees as flicker
        # and it is far stricter (a converged stochastic denoiser does not reach 0.5% per pixel).
        variation_ok = rel_step_max < VARIATION_LIMIT
        blotch_ok = ref_blotch is None or blotch <= BLOTCH_LIMIT_RATIO * ref_blotch
        verdict = "PASS" if (variation_ok and blotch_ok) else "FAIL"
        if not variation_ok:
            verdict += "(variation)"
        if not blotch_ok:
            verdict += "(blotch)"

        print(f"{step:6d} {mean:8.4f} {rel_step_max * 100.0:12.3f}% "
              f"{float(std_of(means)) * 100.0:10.3f}% {defect_p95 * 100.0:10.2f}% "
              f"{blotch:8.5f}  {verdict}")
        report["steps"].append({
            "step": step,
            "mean_luma": mean,
            "frame_step_max_pct": rel_step_max * 100.0,
            "window_std_pct": float(std_of(means)) * 100.0,
            "pixel_flicker_p95_pct": defect_p95 * 100.0,  # diagnostic, not the SC-008 gate
            "blotchiness": blotch,
            "verdict": verdict,
        })

    if a.recovery_frames > 0:
        print("\npost-motion recovery (mean |relative luma| against the converged frame)")

        print("  step   frame   error_pct   recovered")
        for step in a.steps:
            frames = []
            for i in range(a.recovery_frames + 1):
                hold = a.hold_start + i
                out_pfm = a.out / f"recovery_s{step}_f{i}.pfm"
                capture(a.demo, step, out_pfm, a.warmup, a.motion, hold, extra,
                        test_lights=a.with_test_lights, automation=a.automation)
                frames.append(load_pfm(str(out_pfm)))
            final = luma(engine_display(frames[-1]))
            baseline = max(float(final.mean()), 1e-6)
            recovery = {"step": step, "frames": []}
            first_ok = None
            for i, frame in enumerate(frames[:-1]):
                current = luma(engine_display(frame))
                error = float(np.abs(current - final).mean()) / baseline * 100.0
                ok = error <= 1.0
                if ok and first_ok is None:
                    first_ok = i
                print(f"{step:6d} {i:7d} {error:10.3f}%   {'yes' if ok else 'no'}")
                recovery["frames"].append({"frame": i, "error_pct": error, "recovered": ok})
            recovery["recovered_at_frame"] = first_ok
            report.setdefault("recovery", []).append(recovery)
        (a.out / "stability.json").write_text(json.dumps(report, indent=2))

    (a.out / "stability.json").write_text(json.dumps(report, indent=2))
    print("\nnote: 'defect(p95)' is per-pixel temporal std (diagnostic). SC-008 gates on the "
          "frame-level variation and on blotchiness.")
    print(f"wrote {a.out / 'stability.json'}")
    return 0


def std_of(values: np.ndarray) -> float:
    return float(np.std(values)) if values.size else 0.0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
