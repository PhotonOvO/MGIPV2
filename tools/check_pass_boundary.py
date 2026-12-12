#!/usr/bin/env python3
"""Pass boundary guard — A313/A314/A316/A319.

`render/passes/*` must not read the frame's binding environment back off
`GPUDrivenRenderer`: that reverse dependency is what keeps a pass from moving
into its own module (A313), and per-feature getters are exactly the Service
Locator shape A319 forbids. Since AR-M02 the environment is published once per
frame in `render/PassBindings.h` and reached through `PassContext::passBindings`.

Signals (counted over `render/passes/*.cpp|*.h`):

  binding_getter   `m_renderer->get{Camera,Draw,GraphicsMaterial,LightingScene}ArgumentTable(`
                   `m_renderer->get{Scene,Display}Extent(`
                   `m_renderer->getTemporalFrameCounter(`
  renderer_deref   every `m_renderer->` site (A313 progress, ratchet only)
  renderer_include `#include "../GPUDrivenRenderer.h"` in a pass source (ratchet only);
                   a pass that no longer needs the renderer must not re-add it
  visibility_getter `m_renderer->getGPUCulling*(` sites: the remaining ring handles a pass
                   still asks the renderer for. They belong in VisibilityFrameData, so this
                   count is the migration target (ratchet only)

Ratchet model, same as `tools/check_rhi_boundary.py`:

  current_file_count <= baseline_file_count -> PASS
  new file (not in baseline) with count > 0  -> FAIL
  total > baseline total                     -> FAIL with the regression delta

`--update-baseline` refuses to increase any count, so a migration can only be
recorded after it actually removed call sites. Per-file counts are compared
unconditionally (a drop in one pass cannot pay for a new site in another), and a
missing baseline fails the check so deleting the file cannot disable the guard.

As of AR-M02-F the `binding_getter` signal is 0: the last exception
(`FlaxDDGIPass::plansFullOutputUpdate`, a predicate evaluated outside pass
execution) now takes the frame serial as an explicit argument. Any new
binding-environment read in `render/passes` is therefore a hard failure, and a
per-file increase can never be paid for by a drop elsewhere.

Usage:
  python3 tools/check_pass_boundary.py --root .
  python3 tools/check_pass_boundary.py --root . --update-baseline
"""

import argparse
import json
import os
import re
import sys
from pathlib import Path

BASELINE_NAME = ".pass-boundary-baseline.json"
SCAN_DIRS = ["render/passes"]

SIGNALS = {
    # Binding environment that PassBindings now owns.
    "binding_getter": re.compile(
        r"m_renderer->get(?:Camera|Draw|GraphicsMaterial|LightingScene)ArgumentTable\s*\("
        r"|m_renderer->get(?:Scene|Display)Extent\s*\("
        r"|m_renderer->getTemporalFrameCounter\s*\("
    ),
    # A313 progress metric: pass still holds/uses a GPUDrivenRenderer pointer.
    "renderer_deref": re.compile(r"m_renderer->"),
    # A313: once a pass is renderer-free it must not regain the dependency.
    "renderer_include": re.compile(r'#\s*include\s*"\.\./GPUDrivenRenderer\.h"'),
    # A317 migration target: the culling handles a pass still reads off the renderer.
    "visibility_getter": re.compile(r"m_renderer->getGPUCulling[A-Za-z]*\s*\("),
}


def iter_sources(root):
    for scan_dir in SCAN_DIRS:
        base = root / scan_dir
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.suffix in (".h", ".cpp") and path.is_file():
                yield path


def scan(root):
    results = {name: {"total": 0, "files": {}} for name in SIGNALS}
    for path in iter_sources(root):
        rel = path.relative_to(root).as_posix()
        try:
            text = path.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        for name, pattern in SIGNALS.items():
            counts = pattern.findall(text)
            if counts:
                results[name]["total"] += len(counts)
                results[name]["files"][rel] = len(counts)
    return results


def load_baseline(path):
    if not path.is_file():
        return {"version": 1, "signals": {}}
    return json.loads(path.read_text(encoding="utf-8"))


def compare(current, baseline):
    """Returns (failed, lines, regressions, new_signals).

    Per-file counts are compared unconditionally: a drop in one file must never pay
    for an increase in another (a compensating migration would otherwise keep the
    total flat while reintroducing the reverse dependency somewhere new).

    A signal that is absent from the baseline is a *new* signal. It fails the check
    because an unconstrained signal is not a guard, but `--update-baseline` may
    record it: extending the guard is an explicit action, not a silent one.
    """
    failed = False
    lines = []
    regressions = []
    new_signals = []
    signals = baseline.get("signals") or {}
    if not signals:
        return True, ["FAIL [baseline]: no baseline recorded; run --update-baseline "
                      "(a missing baseline must not disable the guard)"], [], []
    for name, data in current.items():
        if name not in signals:
            failed = True
            new_signals.append(name)
            lines.append(f"FAIL [{name}]: new signal with {data['total']} sites; "
                         "run --update-baseline to record it")
            continue
        base = signals[name]
        base_total = base.get("total", 0)
        base_files = base.get("files", {})
        increases = [(rel, base_files.get(rel, 0), count)
                     for rel, count in sorted(data["files"].items())
                     if count > base_files.get(rel, 0)]
        if data["total"] > base_total or increases:
            failed = True
            delta = data["total"] - base_total
            lines.append(f"FAIL [{name}]: {data['total']}/{base_total}"
                         + (f" (+{delta})" if delta > 0 else " (per-file increase)"))
            for rel, old, count in increases:
                lines.append(f"  REGRESSION {rel}: {count} (baseline {old})")
                regressions.append((name, rel, old, count))
        else:
            lines.append(f"PASS [{name}]: {data['total']}/{base_total}")
    return failed, lines, regressions, new_signals


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", default=".", help="project root (default: cwd)")
    parser.add_argument("--baseline", default=BASELINE_NAME,
                        help=f"baseline JSON path relative to --root (default: {BASELINE_NAME})")
    parser.add_argument("--update-baseline", action="store_true",
                        help="record the current counts, refusing any increase")
    args = parser.parse_args()

    root = Path(args.root).resolve()
    baseline_path = Path(args.baseline)
    if not baseline_path.is_absolute():
        baseline_path = root / baseline_path

    current = scan(root)
    baseline = load_baseline(baseline_path)
    bootstrapping = not baseline.get("signals")
    failed, lines, regressions, new_signals = compare(current, baseline)
    for line in lines:
        print(line)
    if bootstrapping:
        print(f"WARNING: no baseline at {baseline_path}; "
              "this run fails until --update-baseline records the honest count")

    if args.update_baseline:
        # Bootstrapping writes the honest first snapshot and a new signal may be
        # recorded, but no existing count may ever increase.
        if regressions:
            print("\nERROR: --update-baseline refused: counts regressed.")
        else:
            out = {"version": 1,
                   "description": "Pass boundary ratchet (A313/A314/A316/A319). "
                                  "Counts may only decrease.",
                   "signals": {name: {"total": data["total"], "files": data["files"]}
                               for name, data in current.items()}}
            baseline_path.write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
            print(f"\nBaseline updated: {baseline_path}")
            # The written snapshot is the new reference; the counts are no longer
            # a regression against themselves.
            failed = False

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
