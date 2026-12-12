"""Deterministic local checks. Only owner-controlled cases may supply commands."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import platform
import signal
import shutil
import subprocess
import sys
import time
import uuid


def digest(value: object) -> str:
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()


def file_hash(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write_json(path: Path, value: object) -> None:
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(value, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    temporary.replace(path)


def contained(root: Path, relative: str) -> Path:
    path = (root / relative).resolve()
    if Path(relative).is_absolute() or not path.is_relative_to(root.resolve()):
        raise ValueError(f"Path escapes root: {relative}")
    return path


def read_bounded(path: Path, limit: int = 16 * 1024 * 1024) -> str:
    with path.open("rb") as stream:
        return stream.read(limit).decode("utf-8", errors="replace")


class WindowsJob:
    """Kill-on-close job, limited to processes created by this invocation."""

    def __init__(self, process: subprocess.Popen):
        import ctypes
        from ctypes import wintypes

        class IO(ctypes.Structure):
            _fields_ = [(n, ctypes.c_ulonglong) for n in
                        ("read_ops", "write_ops", "other_ops", "read_bytes", "write_bytes", "other_bytes")]

        class Basic(ctypes.Structure):
            _fields_ = [("process_time", ctypes.c_longlong), ("job_time", ctypes.c_longlong),
                        ("flags", wintypes.DWORD), ("min_ws", ctypes.c_size_t),
                        ("max_ws", ctypes.c_size_t), ("active", wintypes.DWORD),
                        ("affinity", ctypes.c_size_t), ("priority", wintypes.DWORD),
                        ("scheduling", wintypes.DWORD)]

        class Extended(ctypes.Structure):
            _fields_ = [("basic", Basic), ("io", IO), ("process_mem", ctypes.c_size_t),
                        ("job_mem", ctypes.c_size_t), ("peak_process", ctypes.c_size_t),
                        ("peak_job", ctypes.c_size_t)]

        self.kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        self.kernel.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
        self.kernel.CreateJobObjectW.restype = wintypes.HANDLE
        self.kernel.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
        self.kernel.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
        self.kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        self.handle = self.kernel.CreateJobObjectW(None, None)
        if not self.handle:
            raise ctypes.WinError(ctypes.get_last_error())
        limits = Extended()
        limits.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if (not self.kernel.SetInformationJobObject(self.handle, 9, ctypes.byref(limits), ctypes.sizeof(limits))
                or not self.kernel.AssignProcessToJobObject(self.handle, int(process._handle))):
            error = ctypes.WinError(ctypes.get_last_error())
            self.close()
            raise error

    def close(self) -> None:
        if self.handle:
            self.kernel.CloseHandle(self.handle)
            self.handle = None


def execute(argv: list[str], cwd: Path, output: Path, timeout: float,
            env: dict[str, str] | None = None, input_text: str = "",
            max_log_bytes: int = 16 * 1024 * 1024) -> dict:
    """No shell interpolation, bounded duration/logs, no process-name termination."""
    output.mkdir(parents=True, exist_ok=False)
    if not argv or timeout <= 0:
        raise ValueError("Nonempty argv and positive timeout required")
    start = time.monotonic()
    status, reason, code = "BLOCKED", "launch", None
    process, job = None, None
    (output / "stdin.txt").write_text(input_text, encoding="utf-8")
    with (output / "stdin.txt").open("rb") as stdin, (output / "stdout.log").open("wb") as stdout, \
            (output / "stderr.log").open("wb") as stderr:
        try:
            process = subprocess.Popen(argv, cwd=cwd, env={**os.environ, **(env or {})},
                                       stdin=stdin, stdout=stdout, stderr=stderr,
                                       start_new_session=os.name != "nt")
            if os.name == "nt":
                job = WindowsJob(process)
            while process.poll() is None:
                if time.monotonic() - start > timeout:
                    status, reason = "FAIL", "timeout"
                    break
                if sum((output / n).stat().st_size for n in ("stdout.log", "stderr.log")) > max_log_bytes:
                    status, reason = "FAIL", "log_limit"
                    break
                time.sleep(0.02)
            else:
                code = process.returncode
                status, reason = ("PASS", "exit_zero") if code == 0 else ("FAIL", "exit_nonzero")
        except OSError as error:
            stderr.write(str(error).encode("utf-8"))
        finally:
            if job:
                job.close()
            elif process:
                if os.name != "nt":
                    try:
                        os.killpg(process.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                elif process.poll() is None:
                    process.kill()
            if process:
                process.wait()
                code = process.returncode
    result = {"argv": argv, "cwd": str(cwd), "status": status, "reason": reason,
              "exit_code": code, "duration_s": time.monotonic() - start}
    if sum((output / n).stat().st_size for n in ("stdout.log", "stderr.log")) > max_log_bytes:
        result.update(status="FAIL", reason="log_limit")
    write_json(output / "process.json", result)
    return result


def preflight(case: dict, root: Path) -> list[str]:
    missing = [p for p in case.get("requires", []) if not contained(root, p).exists()]
    missing += [p for p in case.get("tools", []) if not shutil.which(p)]
    if case.get("availability") == "BLOCKED":
        missing.append(case.get("reason", "Worker not configured"))
    return missing


def validate(case: dict, root: Path, output: Path, sha: str, policy_hash: str,
             substitutions: dict[str, str] | None = None) -> dict:
    """Run one case and seal logs/outputs. Missing preflight is never PASS."""
    values = {"root": str(root), "python": sys.executable,
              "output": str(output), **(substitutions or {})}
    argv = [part.format_map(values) for part in case["argv"]]
    missing = preflight(case, root)
    if missing:
        output.mkdir(parents=True, exist_ok=False)
        result = {"status": "BLOCKED", "reason": "missing_environment", "exit_code": None,
                  "duration_s": 0, "argv": argv, "missing": missing,
                  "detail": case.get("reason", "Preflight requirement not met")}
    else:
        result = execute(argv, root, output, case["timeout"], case.get("env"))
        text = "\n".join(read_bounded(output / n)
                         for n in ("stdout.log", "stderr.log"))
        if result["status"] == "PASS":
            if (any(marker not in text for marker in case.get("required_markers", []))
                    or any(marker in text for marker in case.get("forbidden_markers", []))):
                result.update(status="FAIL", reason="markers")
            # Declared artifacts must be generated inside this unique run directory.
            for relative in case.get("outputs", []):
                if not contained(output, relative).is_file():
                    result.update(status="FAIL", reason="missing_output")
    artifacts = {p.relative_to(output).as_posix(): file_hash(p)
                 for p in output.rglob("*") if p.is_file() and not p.is_symlink()}
    result.update(schema_version=1, check_id=case["id"], candidate_sha=sha,
                  policy_hash=policy_hash, case_hash=digest(case), run_id=uuid.uuid4().hex,
                  environment={"os": platform.platform(), "python": platform.python_version()},
                  artifacts=artifacts)
    write_json(output / "result.json", result)
    return result


def verify_evidence(result: dict, directory: Path) -> bool:
    try:
        if json.loads((directory / "result.json").read_text(encoding="utf-8")) != result:
            return False
        if result["status"] == "PASS" and not result["artifacts"]:
            return False
        return all(not contained(directory, p).is_symlink()
                   and file_hash(contained(directory, p)) == expected
                   for p, expected in result["artifacts"].items())
    except (OSError, ValueError, KeyError):
        return False
