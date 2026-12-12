"""Owner-controlled CMake configure/build and optional CPU contract check."""
import argparse
from pathlib import Path
import subprocess


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--kind", choices=["demo", "contract"], required=True)
    args = parser.parse_args()
    commands = [["cmake", "--preset", "x64-debug", "-S", str(args.root), "-B", str(args.build)]]
    if args.kind == "contract":
        commands[0] += ["-DDEMO_RHI_CONTRACT_ONLY=ON", "-DBUILD_TESTING=ON"]
        commands.append(["cmake", "--build", str(args.build), "--parallel", "2", "--target", "rhi_public_contract_tests"])
        commands.append(["ctest", "--test-dir", str(args.build), "--output-on-failure",
                         "--no-tests=error", "-R", "^rhi_public_contract$", "--output-junit", str(args.build.parent / "ctest.xml")])
    else:
        commands.append(["cmake", "--build", str(args.build), "--parallel", "2", "--target", "Demo"])
    for command in commands:
        print(command, flush=True)
        result = subprocess.run(command, cwd=args.root, check=False)
        if result.returncode:
            return result.returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
