"""Inventory the current checkout or execute an owner-controlled validation case."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import platform
import re
import shutil
import sys

from tools.agent import workspace
from tools.validation.runner import digest, file_hash, validate, write_json


def audit(root: Path) -> dict:
    cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    sources = sorted(set(re.findall(r"\btests/[A-Za-z0-9_./-]+\.(?:cpp|py|h)", cmake)))
    return {
        "base_sha": workspace.identity(root),
        "branch": workspace.git(root, "branch", "--show-current"),
        "dirty": not workspace.clean(root),
        "os": platform.platform(), "python": platform.python_version(),
        "tools": {tool: shutil.which(tool) for tool in ("pi", "node", "cmake", "ctest", "ninja", "cl", "slangc", "dxc", "adb", "xcrun")},
        "cmake_test_source_inventory": {p: (root / p).is_file() for p in sources},
        "cmake_inventory_note": "Static source references, not a configured CTest inventory",
        "presets": json.loads((root / "CMakePresets.json").read_text(encoding="utf-8")),
        "boundary_baseline_present": (root / ".rhi-boundary-baseline.json").is_file(),
        "contracts": {p: file_hash(root / p) for p in ("AGENTS.md", "tools/VULKAN_SMOKE_RUNBOOK.md") if (root / p).is_file()},
        "platforms": {"windows_vulkan": "PENDING_RUNTIME", "windows_d3d12": "PENDING_RUNTIME",
                      "macos_metal4": "PENDING_APPLE_ENVIRONMENT", "android": "PENDING_DEVICE", "ios": "PENDING_DEVICE"},
    }


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["audit", "run"])
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--policy", type=Path)
    parser.add_argument("--case")
    args = parser.parse_args(argv)
    try:
        root, output = args.root.resolve(), args.output.resolve()
        if output == root or (output.is_relative_to(root) and output.parts[len(root.parts)] != "out"):
            raise ValueError("Evidence must be external or inside ignored out/")
        if args.action == "audit":
            output.mkdir(parents=True, exist_ok=False)
            result = audit(root)
            write_json(output / "environment.json", result)
            print(json.dumps(result, indent=2))
            return 0
        if not args.policy or not args.case:
            parser.error("run requires --policy and --case")
        policy = json.loads(args.policy.read_text(encoding="utf-8"))
        cases = [c for c in policy["cases"] if c["id"] == args.case]
        if len(cases) != 1:
            raise ValueError("Unknown/duplicate case ID")
        if not workspace.clean(root):
            raise ValueError("Dirty checkout: run checks on a committed clean candidate worktree")
        result = validate(cases[0], root, output, workspace.identity(root), digest(policy),
                          {"trusted_root": str(Path(__file__).resolve().parents[2]), "build": str(output / "build")})
        print(json.dumps(result, indent=2))
        return {"PASS": 0, "FAIL": 1}.get(result["status"], 2)
    except (ValueError, OSError, KeyError) as error:
        print(f"BLOCKED: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
