"""Read Codex account windows without inference and park the serial scheduler."""
import json
import os
from pathlib import Path
import signal
import subprocess
import threading
import time
import uuid

from tools.agent.core import ContractError
from tools.agent.pi import Pi
from tools.validation.runner import WindowsJob, write_json


RESERVE = 5
WINDOWS = {300: "5h", 10080: "week"}


def windows(result: dict) -> dict:
    buckets = result.get("rateLimitsByLimitId") or {}
    bucket = buckets.get("codex") or result.get("rateLimits")
    if not isinstance(bucket, dict) or bucket.get("limitId") not in (None, "codex"):
        raise ContractError("Missing Codex quota bucket")
    limits = {}
    for key in ("primary", "secondary"):
        entry = bucket.get(key)
        if not isinstance(entry, dict):
            raise ContractError("Missing Codex quota window")
        used, minutes, reset = (entry.get(field) for field in ("usedPercent", "windowDurationMins", "resetsAt"))
        if (type(used) not in (int, float) or not 0 <= used <= 100
                or type(minutes) is not int or minutes not in WINDOWS
                or (reset is not None and type(reset) is not int)):
            raise ContractError("Invalid Codex quota window")
        limits[WINDOWS[minutes]] = {"remaining": 100 - used, "reset": reset}
    if len(limits) != 2:
        raise ContractError("Expected both 5h and weekly windows")
    return limits


def read_limits(prefix: list[str], state: Path) -> dict:
    with subprocess.Popen([*prefix, "app-server", "--stdio"], cwd=state, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                          start_new_session=os.name != "nt") as process:
        job = None

        def stop():
            if job:
                job.close()
            elif os.name == "nt":
                process.kill()
            else:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass

        def send(message):
            process.stdin.write((json.dumps(message) + "\n").encode())
            process.stdin.flush()

        def receive(request_id):
            while line := process.stdout.readline(1024 * 1024):
                reply = json.loads(line)
                if reply.get("id") == request_id and "method" not in reply:
                    if not isinstance(reply.get("result"), dict):
                        raise ContractError("Codex quota RPC rejected")
                    return reply["result"]
            raise ContractError("Codex quota RPC unavailable")

        timer = threading.Timer(30, stop)
        try:
            if os.name == "nt":
                job = WindowsJob(process)
            timer.start()
            send({"method": "initialize", "id": 1,
                  "params": {"clientInfo": {"name": "mgip_quota", "version": "1.0"}}})
            receive(1)
            send({"method": "initialized", "params": {}})
            send({"method": "account/rateLimits/read", "id": 2})
            return windows(receive(2))
        finally:
            timer.cancel()
            if timer.ident is not None:
                timer.join()
            stop()


class Quota:
    def __init__(self, state: Path, prefix: list[str], watcher: Pi):
        self.state = state
        self.prefix = prefix
        self.watcher = watcher
        self.status = state / "quota.json"

    def arm(self, limits: dict) -> int:
        prompt = ('Arm a quota recheck timer. Return only {"poll_seconds":300}, integer 60..900. '
                  'No tools, no authorization decisions. Windows: ' + json.dumps(limits))
        try:
            (self.state / "timers").mkdir(exist_ok=True)
            reply = self.watcher.ask(prompt, self.state / "timers" / uuid.uuid4().hex)
            seconds = reply.get("poll_seconds")
            if type(seconds) is int and 60 <= seconds <= 900:
                return seconds
        except (OSError, ValueError):
            pass
        return 300

    def wait(self, role: str) -> bool:
        interval = None
        waited = False
        while True:
            if (self.state / "pause.request").exists():
                raise ContractError("Manual pause overrides quota recovery")
            try:
                limits = read_limits(self.prefix, self.state)
            except (OSError, ValueError, TypeError, AttributeError):
                limits = {}
            now = int(time.time())
            low = [item for item in limits.values() if item["remaining"] <= RESERVE]
            snapshot = {"role": role, "windows": limits, "checked_at": now}
            if (self.state / "pause.request").exists():
                raise ContractError("Manual pause overrides quota recovery")
            if limits and not low:
                write_json(self.status, {**snapshot, "state": "AVAILABLE"})
                return waited
            if low and interval is None:
                interval = self.arm(limits)
            waited = True
            poll = interval or 300
            resets = [item["reset"] for item in low if item["reset"] and item["reset"] > now]
            now = int(time.time())
            delay = min(poll, max(1, min(resets) - now + 1)) if resets else poll
            write_json(self.status, {**snapshot, "state": "WAITING_QUOTA" if limits else "QUOTA_UNKNOWN",
                                     "next_check": now + delay})
            self.sleep(delay)

    def sleep(self, delay: int):
        deadline = time.monotonic() + delay
        while (remaining := deadline - time.monotonic()) > 0:
            if (self.state / "pause.request").exists():
                raise ContractError("Manual pause overrides quota recovery")
            time.sleep(min(2, remaining))
