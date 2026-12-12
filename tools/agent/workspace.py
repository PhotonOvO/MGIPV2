"""Apply model proposals only after a literal file allowlist check."""
from __future__ import annotations

from pathlib import Path
import subprocess

from tools.agent.core import ContractError, ScopeError, check_paths


def git(root: Path, *args: str, input_text: str | None = None) -> str:
    result = subprocess.run(["git", "-c", "core.hooksPath=", "-c", "submodule.recurse=false",
                             *args], cwd=root, input=input_text.encode("utf-8") if input_text is not None else None,
                            capture_output=True, timeout=60)
    if result.returncode:
        raise ContractError(f"git {' '.join(args[:3])}: {result.stderr.decode('utf-8', errors='replace').strip()}")
    output = result.stdout.decode("utf-8")
    return output if args[0] == "diff" else output.strip()


def identity(root: Path) -> str:
    return git(root, "rev-parse", "HEAD")


def clean(root: Path) -> bool:
    return not git(root, "status", "--porcelain", "--untracked-files=all", "--ignore-submodules")


def create(root: Path, directory: Path, base: str) -> None:
    if directory.exists():
        raise ContractError("Refusing to reuse an unknown worktree")
    git(root, "worktree", "add", "--detach", str(directory), base)


def pin(root: Path, ref: str, sha: str) -> None:
    entries = git(root, "for-each-ref", "--format=%(refname) %(objectname)", ref)
    existing = dict(line.split(" ", 1) for line in entries.splitlines()).get(ref)
    if existing is None:
        git(root, "update-ref", ref, sha, "0" * len(sha))
    elif existing != sha:
        raise ContractError("Refusing to overwrite a checkpoint ref")


def inspect_patch(root: Path, patch: str, allowed: list[str]) -> None:
    if not clean(root):
        raise ContractError("Candidate worktree is dirty; inspect before resuming")
    if not patch or len(patch.encode()) > 1024 * 1024:
        raise ContractError("Empty or oversized patch")
    if any(token in patch for token in ("new file mode 120000", "new file mode 160000",
                                        "old mode ", "new mode ", "rename from ",
                                        "rename to ", "copy from ", "GIT binary patch")):
        raise ContractError("Only ordinary text-file patches are supported")
    # Git parses the patch before any file is written. -z disables path quoting.
    stats = git(root, "apply", "--numstat", "-z", input_text=patch)
    paths = []
    for record in stats.split("\0"):
        if record:
            parts = record.split("\t")
            if len(parts) != 3 or parts[0] == "-" or parts[1] == "-":
                raise ContractError("Unsupported patch format")
            paths.append(parts[2])
    if not paths:
        raise ContractError("Patch has no files")
    check_paths(paths, allowed)
    for path in paths:
        target = root / path
        if not target.resolve().is_relative_to(root.resolve()) or target.is_symlink():
            raise ScopeError("Patch targets a symlink or escapes worktree")
        if git(root, "ls-files", "--stage", "--", path).startswith(("120000", "160000")):
            raise ScopeError("Patch targets a symlink/submodule")
    git(root, "apply", "--check", "--index", input_text=patch)


def patch_candidate(root: Path, patch: str, allowed: list[str], title: str) -> str:
    inspect_patch(root, patch, allowed)
    git(root, "apply", "--index", input_text=patch)
    staged = git(root, "diff", "--cached", "--name-only", "-z").split("\0")
    check_paths([p for p in staged if p], allowed)
    git(root, "-c", "commit.gpgsign=false", "commit", "-m", title)
    return identity(root)
