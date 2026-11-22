#!/usr/bin/env python3

"""Generate an Apple Xcode project with the newest supported Xcode install."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import plistlib
import re
import shlex
import subprocess
import sys
from typing import Iterable, Sequence
import xml.etree.ElementTree as ElementTree


ROOT = Path(__file__).resolve().parents[1]
MINIMUM_XCODE_MAJOR = 26

# All generated build trees and the workspace live under <repo>/projects.
PROJECTS_DIR_NAME = "projects"

# CMake names the .xcodeproj after the top-level project() name, which the
# repository CMakeLists sets per platform for the Xcode generator.
PROJECT_FILENAMES = {
    "macos": "DemoMac.xcodeproj",
    "ios-simulator": "DemoIOSSimulator.xcodeproj",
    "ios-device": "DemoIOS.xcodeproj",
}

PLATFORM_OPTIONS = {
    "macos": (
        "projects/build-macos-xcode{major}",
        (
            "-DCMAKE_OSX_SYSROOT=macosx",
            # Pin arm64: an x86_64 CMake running under Rosetta would otherwise
            # default the whole build (and the Slang download) to x86_64.
            "-DCMAKE_OSX_ARCHITECTURES=arm64",
            "-DCMAKE_OSX_DEPLOYMENT_TARGET=26.0",
            "-DDEMO_ENABLE_METAL4=ON",
            "-DDEMO_ENABLE_VULKAN=OFF",
            "-DUSE_SLANG=ON",
        ),
    ),
    "ios-simulator": (
        "projects/build-ios-xcode{major}",
        (
            "-DCMAKE_SYSTEM_NAME=iOS",
            "-DCMAKE_OSX_SYSROOT=iphonesimulator",
            "-DCMAKE_OSX_ARCHITECTURES=arm64",
            "-DCMAKE_OSX_DEPLOYMENT_TARGET=26.0",
            "-DDEMO_ENABLE_METAL4=ON",
            "-DDEMO_ENABLE_VULKAN=OFF",
            "-DUSE_SLANG=ON",
            "-DBUILD_TESTING=OFF",
        ),
    ),
    "ios-device": (
        "projects/build-ios-device-xcode{major}",
        (
            "-DCMAKE_SYSTEM_NAME=iOS",
            "-DCMAKE_OSX_SYSROOT=iphoneos",
            "-DCMAKE_OSX_ARCHITECTURES=arm64",
            "-DCMAKE_OSX_DEPLOYMENT_TARGET=26.0",
            "-DDEMO_ENABLE_METAL4=ON",
            "-DDEMO_ENABLE_VULKAN=OFF",
            "-DUSE_SLANG=ON",
            "-DBUILD_TESTING=OFF",
        ),
    ),
}


# "all" configures every Apple platform tree and joins them in one workspace.
WORKSPACE_PLATFORMS = ("macos", "ios-simulator", "ios-device")
DEFAULT_WORKSPACE_NAME = "MGIP.xcworkspace"

# Scheme -> xcodebuild destination for the per-platform app targets.
WORKSPACE_SCHEMES = {
    "macos": ("Demo", "platform=macOS"),
    "ios-simulator": ("DemoIOSSimulator", "generic/platform=iOS Simulator"),
    "ios-device": ("DemoIOSDevice", "generic/platform=iOS"),
}


class GenerationError(RuntimeError):
    pass


@dataclass(frozen=True)
class XcodeInstallation:
    app_path: Path
    developer_dir: Path
    version_text: str
    version: tuple[int, ...]
    build_version: str
    is_prerelease: bool

    @property
    def major(self) -> int:
        return self.version[0]

    @property
    def display_name(self) -> str:
        prerelease = " prerelease" if self.is_prerelease else ""
        build = f" ({self.build_version})" if self.build_version else ""
        return f"Xcode {self.version_text}{prerelease}{build}"


def parse_version(version_text: str) -> tuple[int, ...]:
    parts = tuple(int(value) for value in re.findall(r"\d+", version_text))
    if not parts:
        raise GenerationError(f"Invalid Xcode version: {version_text!r}")
    return parts


def xcode_app_from_path(candidate: Path) -> Path:
    path = candidate.expanduser().absolute()
    if path.name == "Developer" and path.parent.name == "Contents":
        return path.parent.parent
    if path.name == "Contents" and path.parent.suffix.lower() == ".app":
        return path.parent
    return path


def read_xcode_installation(candidate: Path) -> XcodeInstallation | None:
    app_path = xcode_app_from_path(candidate)
    info_path = app_path / "Contents" / "Info.plist"
    version_path = app_path / "Contents" / "version.plist"
    developer_dir = app_path / "Contents" / "Developer"
    xcodebuild = developer_dir / "usr" / "bin" / "xcodebuild"
    if app_path.suffix.lower() != ".app" or not info_path.is_file() or not xcodebuild.is_file():
        return None

    try:
        with info_path.open("rb") as stream:
            info = plistlib.load(stream)
    except (OSError, plistlib.InvalidFileException):
        return None

    if info.get("CFBundleIdentifier") != "com.apple.dt.Xcode":
        return None

    version_info: dict[str, object] = {}
    if version_path.is_file():
        try:
            with version_path.open("rb") as stream:
                version_info = plistlib.load(stream)
        except (OSError, plistlib.InvalidFileException):
            version_info = {}

    version_text = str(
        version_info.get("CFBundleShortVersionString")
        or info.get("CFBundleShortVersionString", "")
    )
    try:
        version = parse_version(version_text)
    except GenerationError:
        return None

    name = app_path.name.lower()
    prerelease_markers = ("beta", "preview", "release candidate", "-rc", "_rc")
    is_prerelease = any(marker in name for marker in prerelease_markers)
    return XcodeInstallation(
        app_path=app_path,
        developer_dir=developer_dir,
        version_text=version_text,
        version=version,
        build_version=str(
            version_info.get("ProductBuildVersion") or info.get("DTXcodeBuild", "")
        ),
        is_prerelease=is_prerelease,
    )


def _directory_candidates(directory: Path) -> Iterable[Path]:
    try:
        children = tuple(directory.iterdir())
    except OSError:
        return ()
    return (
        child
        for child in children
        if child.is_dir()
        and child.suffix.lower() == ".app"
        and child.name.lower().startswith("xcode")
    )


def _selected_developer_dir() -> Path | None:
    try:
        result = subprocess.run(
            ("xcode-select", "-p"),
            check=False,
            capture_output=True,
            text=True,
        )
    except OSError:
        return None
    value = result.stdout.strip()
    return Path(value) if result.returncode == 0 and value else None


def discover_xcodes(
    *,
    search_roots: Sequence[Path] | None = None,
    extra_candidates: Sequence[Path] = (),
    include_system_selection: bool = True,
) -> list[XcodeInstallation]:
    if search_roots is None:
        search_roots = (
            Path("/Applications"),
            Path.home() / "Applications",
            Path.home() / "Downloads",
        )

    candidates: list[Path] = list(extra_candidates)
    for root in search_roots:
        if root.suffix.lower() == ".app":
            candidates.append(root)
        else:
            candidates.extend(_directory_candidates(root))

    extra_search_paths = os.environ.get("MGIP_XCODE_SEARCH_PATHS", "")
    for value in extra_search_paths.split(os.pathsep):
        if not value:
            continue
        path = Path(value)
        if path.suffix.lower() == ".app":
            candidates.append(path)
        else:
            candidates.extend(_directory_candidates(path))

    if include_system_selection:
        developer_dir = os.environ.get("DEVELOPER_DIR")
        if developer_dir:
            candidates.append(Path(developer_dir))
        selected = _selected_developer_dir()
        if selected is not None:
            candidates.append(selected)

    installations: list[XcodeInstallation] = []
    seen: set[Path] = set()
    for candidate in candidates:
        installation = read_xcode_installation(candidate)
        if installation is None:
            continue
        try:
            identity = installation.app_path.resolve()
        except OSError:
            identity = installation.app_path
        if identity in seen:
            continue
        seen.add(identity)
        installations.append(installation)
    return installations


def _version_key(installation: XcodeInstallation) -> tuple[object, ...]:
    padded_version = installation.version[:4] + (0,) * max(0, 4 - len(installation.version))
    stable_tiebreaker = 0 if installation.is_prerelease else 1
    return padded_version, stable_tiebreaker, installation.build_version, str(installation.app_path)


def select_xcode(
    installations: Sequence[XcodeInstallation],
    minimum_major: int = MINIMUM_XCODE_MAJOR,
) -> XcodeInstallation:
    supported = [installation for installation in installations if installation.major >= minimum_major]
    if supported:
        return max(supported, key=_version_key)

    if installations:
        found = ", ".join(
            f"{installation.version_text} at {installation.app_path}"
            for installation in sorted(installations, key=_version_key, reverse=True)
        )
        raise GenerationError(
            f"Xcode {minimum_major} or newer is required; found only: {found}"
        )
    raise GenerationError(
        f"Xcode {minimum_major} or newer was not found. Use --xcode /path/to/Xcode.app."
    )


def resolve_explicit_xcode(path: Path) -> XcodeInstallation:
    installation = read_xcode_installation(path)
    if installation is None:
        raise GenerationError(f"Not a valid Xcode application or Developer directory: {path}")
    if installation.major < MINIMUM_XCODE_MAJOR:
        raise GenerationError(
            f"Xcode {MINIMUM_XCODE_MAJOR} or newer is required; "
            f"{installation.app_path} is {installation.version_text}."
        )
    return installation


def default_build_dir(source_dir: Path, platform: str, xcode_major: int) -> Path:
    directory_template, _ = PLATFORM_OPTIONS[platform]
    return source_dir / directory_template.format(major=xcode_major)


def configure_command(
    source_dir: Path,
    build_dir: Path,
    platform: str,
    extra_cmake_args: Sequence[str],
) -> list[str]:
    _, platform_options = PLATFORM_OPTIONS[platform]
    return [
        "cmake",
        "-S",
        str(source_dir),
        "-B",
        str(build_dir),
        "-G",
        "Xcode",
        *platform_options,
        *extra_cmake_args,
    ]


def workspace_project_location(workspace_dir: Path, project_path: Path) -> str:
    relative = os.path.relpath(project_path.resolve(), workspace_dir.resolve())
    return f"group:{relative}"


def existing_workspace_projects(workspace_path: Path) -> list[Path]:
    """Keep previously exported projects that still exist on disk."""
    contents = workspace_path / "contents.xcworkspacedata"
    if not contents.is_file():
        return []
    try:
        tree = ElementTree.parse(contents)
    except ElementTree.ParseError:
        return []
    workspace_dir = workspace_path.parent
    projects: list[Path] = []
    for reference in tree.getroot().iter("FileRef"):
        location = reference.get("location", "")
        kind, _, value = location.partition(":")
        if kind not in ("group", "absolute") or not value:
            continue
        path = Path(value)
        if kind == "group":
            path = workspace_dir / path
        if path.suffix == ".xcodeproj" and path.is_dir():
            projects.append(path.resolve())
    return projects


def write_workspace(workspace_path: Path, project_paths: Sequence[Path]) -> Path:
    """Create or merge an .xcworkspace referencing the given Xcode projects."""
    workspace_dir = workspace_path.parent
    merged: list[Path] = []
    seen: set[Path] = set()
    for path in [*existing_workspace_projects(workspace_path), *project_paths]:
        resolved = path.resolve()
        if resolved in seen:
            continue
        seen.add(resolved)
        merged.append(resolved)

    workspace = ElementTree.Element("Workspace", {"version": "1.0"})
    for path in merged:
        ElementTree.SubElement(
            workspace,
            "FileRef",
            {"location": workspace_project_location(workspace_dir, path)},
        )
    workspace_path.mkdir(parents=True, exist_ok=True)
    contents = workspace_path / "contents.xcworkspacedata"
    ElementTree.indent(workspace, space="   ")
    ElementTree.ElementTree(workspace).write(
        contents, encoding="UTF-8", xml_declaration=True
    )
    return workspace_path


def parse_args(argv: Sequence[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Generate an Xcode project with the newest installed Xcode 26 or newer. "
            "Xcode 27 prerelease applications are intentionally eligible. "
            "--platform all exports macOS and iOS projects into one MGIP.xcworkspace."
        )
    )
    parser.add_argument(
        "--platform",
        choices=[*PLATFORM_OPTIONS, "all"],
        default="macos",
    )
    parser.add_argument(
        "--workspace",
        type=Path,
        help=(
            "Workspace path (default: <source-dir>/" + PROJECTS_DIR_NAME
            + "/" + DEFAULT_WORKSPACE_NAME + "). "
            "Existing entries pointing at projects on disk are preserved."
        ),
    )
    parser.add_argument(
        "--no-workspace",
        action="store_true",
        help="Generate only the per-platform .xcodeproj without a workspace.",
    )
    parser.add_argument(
        "--xcode",
        type=Path,
        help="Explicit Xcode .app or Contents/Developer path; overrides automatic selection.",
    )
    parser.add_argument("--source-dir", type=Path, default=ROOT)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print the selected Xcode and CMake command without generating files.",
    )
    parser.add_argument(
        "cmake_args",
        nargs=argparse.REMAINDER,
        help="Additional CMake arguments after --.",
    )
    return parser.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    source_dir = args.source_dir.expanduser().absolute()
    if not (source_dir / "CMakeLists.txt").is_file():
        raise GenerationError(f"Source directory has no CMakeLists.txt: {source_dir}")

    override = args.xcode
    if override is None and os.environ.get("MGIP_XCODE_APP"):
        override = Path(os.environ["MGIP_XCODE_APP"])

    if override is not None:
        selected = resolve_explicit_xcode(override)
    else:
        selected = select_xcode(discover_xcodes())

    platforms = (
        WORKSPACE_PLATFORMS if args.platform == "all" else (args.platform,)
    )
    if args.build_dir is not None and len(platforms) > 1:
        raise GenerationError("--build-dir cannot be combined with --platform all")

    extra_cmake_args = list(args.cmake_args)
    if extra_cmake_args and extra_cmake_args[0] == "--":
        extra_cmake_args.pop(0)

    build_dirs = {
        platform: (
            args.build_dir.expanduser().absolute()
            if args.build_dir is not None
            else default_build_dir(source_dir, platform, selected.major)
        )
        for platform in platforms
    }
    commands = {
        platform: configure_command(
            source_dir, build_dirs[platform], platform, extra_cmake_args
        )
        for platform in platforms
    }
    workspace_path = (
        args.workspace.expanduser().absolute()
        if args.workspace is not None
        else source_dir / PROJECTS_DIR_NAME / DEFAULT_WORKSPACE_NAME
    )

    print(f"Selected: {selected.display_name}")
    print(f"Xcode app: {selected.app_path}")
    print(f"Developer directory: {selected.developer_dir}")
    for platform in platforms:
        print(f"[{platform}] Build directory: {build_dirs[platform]}")
        print(f"[{platform}] Configure command: {shlex.join(commands[platform])}")
    if not args.no_workspace:
        print(f"Workspace: {workspace_path}")
    if args.dry_run:
        return 0
    sys.stdout.flush()

    environment = os.environ.copy()
    environment["DEVELOPER_DIR"] = str(selected.developer_dir)
    project_paths: list[Path] = []
    for platform in platforms:
        try:
            result = subprocess.run(commands[platform], env=environment, check=False)
        except OSError as error:
            raise GenerationError(f"Could not execute CMake: {error}") from error
        if result.returncode != 0:
            return result.returncode
        project_path = build_dirs[platform] / PROJECT_FILENAMES[platform]
        project_paths.append(project_path)
        print(f"Generated [{platform}]: {project_path}", flush=True)

    if args.no_workspace:
        open_target = project_paths[0]
    else:
        open_target = write_workspace(workspace_path, project_paths)
        print(f"Workspace: {open_target}")

    print(
        "Open with: "
        + shlex.join(("open", "-a", str(selected.app_path), str(open_target)))
    )
    developer_prefix = (
        f"DEVELOPER_DIR={shlex.quote(str(selected.developer_dir))} "
    )
    if args.no_workspace:
        platform = platforms[0]
        scheme = WORKSPACE_SCHEMES[platform][0]
        print(
            "Build with: "
            + developer_prefix
            + shlex.join(
                ("cmake", "--build", str(build_dirs[platform]), "--target", scheme)
            )
        )
    else:
        for platform in platforms:
            scheme, destination = WORKSPACE_SCHEMES[platform]
            print(
                f"Build [{platform}] with: "
                + developer_prefix
                + shlex.join(
                    (
                        "xcodebuild",
                        "-workspace",
                        str(workspace_path),
                        "-scheme",
                        scheme,
                        "-destination",
                        destination,
                        "build",
                    )
                )
            )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except GenerationError as error:
        print(f"error: {error}", file=sys.stderr)
        raise SystemExit(2)
