#!/usr/bin/env python3
"""DDGI<->RTGI switch stability for the final editor viewport (quality iteration task 3).

Reads a contiguous HDR frame sequence written by `MGIP_SEQ_DUMP_DIR` (see
`MinimalLatestApp::applyScriptedRtgiToggleAndDump`) and reports, for every switch event:

  * the first frame whose viewport differed from the pre-switch steady state,
  * peak frame-mean brightness step (not a per-pixel flicker metric),
  * frames until the sequence re-enters a band derived from the pre-switch steady state,
  * contour displacement in pixels (phase correlation of gradient magnitude between the
    settled pre-switch and settled post-switch images),
  * the residual brightness offset once settled.

Use absolute frame IDs from filenames, not list offsets. Missing frames, missing event windows,
nonfinite inputs, unobserved switches and excessive displacement fail explicitly. A deferred editor
mode request normally first appears two output samples later. HDR PFM and final display PNG are
separate domains; camera/resize changes must be analysed in their own fixed-shape segments.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
from rt_step_parity import load_pfm  # noqa: E402


def luma(path: Path) -> np.ndarray:
    rgb = (np.asarray(Image.open(path).convert("RGB"), dtype=np.float32) / 255.0
           if path.suffix.lower() == ".png" else load_pfm(str(path)))
    return rgb[..., 0] * 0.2126 + rgb[..., 1] * 0.7152 + rgb[..., 2] * 0.0722


def gradient(img: np.ndarray) -> np.ndarray:
    gy, gx = np.gradient(img)
    return np.hypot(gx, gy)


def contour_shift(a: np.ndarray, b: np.ndarray, search: int = 12) -> tuple[float, float, float]:
    """Measured (dy, dx) aligning b onto a; out-of-search motion is never replaced by zero."""
    ga, gb = gradient(a), gradient(b)
    win = np.outer(np.hanning(ga.shape[0]), np.hanning(ga.shape[1]))
    fa = np.fft.rfft2((ga - ga.mean()) * win)
    fb = np.fft.rfft2((gb - gb.mean()) * win)
    cross = fa * np.conj(fb)
    mag = np.abs(cross)
    cross = cross / np.maximum(mag, 1e-12)
    corr = np.fft.irfft2(cross, s=ga.shape)
    peak = np.unravel_index(int(np.argmax(corr)), corr.shape)
    dy = peak[0] if peak[0] <= corr.shape[0] // 2 else peak[0] - corr.shape[0]
    dx = peak[1] if peak[1] <= corr.shape[1] // 2 else peak[1] - corr.shape[1]
    # Preserve the measured displacement outside the search bound; never report a false zero.
    return float(dy), float(dx), float(corr.max())


def analyse(frames: list[Path], toggles: list[int], settle_frames: int, band_frames: int) -> dict:
    """Absolute frame IDs, bounded event windows and explicit failure verdicts."""
    if not frames or settle_frames < 3 or band_frames < 3:
        raise ValueError('frames and windows of at least three samples required')
    ids = [int(p.stem.removeprefix('frame_')) for p in frames]
    if ids != list(range(ids[0], ids[0] + len(ids))):
        raise ValueError('frame IDs must be unique and contiguous; missing captures are not renumbered')
    if toggles != sorted(set(toggles)) or not toggles:
        raise ValueError('toggle IDs must be nonempty, unique and ordered')
    means = []
    shape = None
    for p in frames:
        img = luma(p)
        if shape is None:
            shape = img.shape
        if img.shape != shape or not np.isfinite(img).all():
            raise ValueError(f'incompatible/nonfinite frame {p}; split camera/resize segments explicitly')
        means.append(float(img.mean()))
    means = np.asarray(means, dtype=np.float64)
    first = ids[0]
    first_toggle = toggles[0] - first
    if first_toggle < band_frames + 1:
        raise ValueError('insufficient quiet pre-switch frames')
    quiet = np.abs(np.diff(means[first_toggle-band_frames-1:first_toggle-1]))
    level = max(float(np.median(means[first_toggle-band_frames-1:first_toggle-1])), 1e-9)
    if level <= 1e-9:
        raise ValueError('pre-switch segment has no rendered luminance')
    band = max(3.0 * float(np.median(quiet)) / level, 0.01)
    deltas = np.abs(np.diff(means))
    report = {'frame_count':len(frames), 'frame_ids':ids, 'toggles':toggles,
              'settle_band_fraction':band, 'band_level':level, 'switches':[], 'failures':[],
              'frame_means':means.tolist()}
    for number,toggle in enumerate(toggles):
        t = toggle-first
        end = (toggles[number+1]-first) if number+1<len(toggles) else len(frames)
        pre = np.arange(t-8,t-1)
        post = np.arange(t+1+settle_frames,t+1+2*settle_frames)
        if pre[0]<0 or post[-1]>=end:
            raise ValueError(f'insufficient isolated pre/post window for toggle {toggle}')
        pre_mean = float(means[pre].mean()); settled_mean=float(means[post].mean())
        onset = next((i for i in range(max(t-1,0),end)
                      if abs(means[i]-pre_mean)/max(pre_mean,1e-9)>band),None)
        recovery = None; fluctuation = None
        if onset is not None:
            for i in range(onset,end-3):
                if np.all(deltas[i:i+3]/level<=band):
                    recovery=i-onset+1
                    fluctuation=float(np.max(deltas[i:min(i+settle_frames,end-1)]/level))
                    break
        dy,dx,correlation=contour_shift(luma(frames[int(pre[-1])]),luma(frames[int(post[-1])]))
        lag=None if onset is None else onset-t
        checks={'onset':lag is not None and 0<=lag<=3,
                'recovery':recovery is not None and recovery<=settle_frames,
                'quiet':fluctuation is not None and fluctuation<=band,
                'contour':dy*dy+dx*dx<=1.0 and correlation>0,
                'nonblack':pre_mean>1e-9 and settled_mean>1e-9}
        switch={'toggle_frame':toggle,'first_changed_frame':None if onset is None else ids[onset],
                'lag_frames':lag,'pre_mean':pre_mean,'settled_mean':settled_mean,
                'settled_offset_fraction':settled_mean/max(pre_mean,1e-9)-1,
                'peak_step_fraction':float(np.max(np.abs(means[t:min(t+12,end)]-pre_mean))/max(pre_mean,1e-9)),
                'recovery_frames':recovery,'settled_fluctuation_fraction':fluctuation,
                'contour_shift_px':[dy,dx],'contour_correlation':correlation,
                'checks':checks,'ok':bool(all(checks.values()))}
        report['switches'].append(switch)
        report['failures'].extend(f'toggle{toggle}:{key}' for key,ok in checks.items() if not ok)
    report['status']='FAIL' if report['failures'] else 'PASS'
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frames", type=Path, help="directory with frame_XXXXX.pfm")
    parser.add_argument("--format", choices=["pfm", "png"], default="pfm", help="raw HDR or final display PNG; never mix domains")
    parser.add_argument("--toggles", default="40,100,160", help="comma separated toggle frames")
    parser.add_argument("--settle-frames", type=int, default=20)
    parser.add_argument("--band-frames", type=int, default=10)
    parser.add_argument("--json", type=Path, default=None)
    args = parser.parse_args()

    frames = sorted(args.frames.glob(f"frame_*.{args.format}"))
    if not frames:
        print("no frames found", file=sys.stderr)
        return 2
    toggles = [int(v) for v in args.toggles.split(",") if v.strip()]
    try:
        report = analyse(frames, toggles, args.settle_frames, args.band_frames)
    except ValueError as error:
        report = {"status":"FAIL", "error":str(error)}
        if args.json is not None:
            args.json.write_text(json.dumps(report, indent=2))
        print(str(error), file=sys.stderr)
        return 2
    report["domain"] = "final display RGB codes /255" if args.format == "png" else "linear HDR luminance"

    print(f"frames={report['frame_count']} settle band={report['settle_band_fraction']*100:.2f}% of frame mean")
    header = (f"{'toggle':>7} {'onset':>6} {'lag':>4} {'peak step':>10} {'level step':>11} "
              f"{'settle':>7} {'post flut':>10} {'shift px':>10} {'corr':>6}")
    print(header)
    for switch in report["switches"]:
        dy, dx = switch["contour_shift_px"]
        onset = "-" if switch["first_changed_frame"] is None else str(switch["first_changed_frame"])
        fluctuation = switch["settled_fluctuation_fraction"]
        print(f"{switch['toggle_frame']:>7} {onset:>6} {str(switch['lag_frames']):>4} "
              f"{switch['peak_step_fraction']*100:>9.2f}% {switch['settled_offset_fraction']*100:>10.2f}% "
              f"{str(switch['recovery_frames']):>7} "
              f"{('n/a' if fluctuation is None else f'{fluctuation*100:.2f}%'):>10} "
              f"{dy:>4.1f},{dx:>4.1f} {switch['contour_correlation']:>6.3f}")
    if args.json is not None:
        args.json.write_text(json.dumps(report, indent=2))
        print(f"json: {args.json}")
    print(f"VERDICT: {report['status']}")
    return 0 if report["status"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
