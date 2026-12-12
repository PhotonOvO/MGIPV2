"""Contracts, persisted state and fail-closed gates for one local milestone."""
from __future__ import annotations

from contextlib import AbstractContextManager
import json
from pathlib import Path, PurePosixPath
import re
import sqlite3
import uuid

from tools.validation.runner import digest, verify_evidence


class ContractError(ValueError):
    pass


class ScopeError(ContractError):
    def __init__(self, message: str, requested=None):
        super().__init__(message)
        self.requested = requested or []


PROTECTED = (".git", ".pi", ".agents", ".codex", "tests", "validation", "roadmap", "tools",
             ".rhi-boundary-baseline.json", ".rhi-boundary-allow")


def safe_path(path: str) -> bool:
    return (isinstance(path, str) and bool(path) and "\\" not in path and ":" not in path
            and not PurePosixPath(path).is_absolute()
            and all(p not in ("", ".", "..") for p in path.split("/"))
            and all(p == p.rstrip(" .") and p.split(".")[0].upper() not in
                    {"CON", "PRN", "AUX", "NUL", *[f"COM{i}" for i in range(1, 10)],
                     *[f"LPT{i}" for i in range(1, 10)]} for p in path.split("/"))
            and not any(c in path for c in "\x00\r\n\t*?[]"))


def check_paths(paths: list[str], allowed: list[str]) -> None:
    for path in [*paths, *allowed]:
        normalized = path.casefold()
        if (not safe_path(path) or PurePosixPath(normalized).name in ("agents.md", "claude.md")
                or any(normalized == p or normalized.startswith(p + "/") for p in PROTECTED)):
            raise ScopeError(f"Protected/invalid path: {path}")
    if not set(paths) <= set(allowed):
        extra = sorted(set(paths) - set(allowed))
        raise ScopeError(f"Out-of-scope diff: {extra}", extra)


def load_plan(path: Path) -> dict:
    plan = json.loads(path.read_text(encoding="utf-8"))
    if "incremental" in plan:
        settings = plan["incremental"]
        if (not isinstance(settings, dict) or not isinstance(settings.get("baseline"), str)
                or not re.fullmatch(r"[0-9a-f]{40}(?:[0-9a-f]{24})?", settings["baseline"])
                or type(settings.get("max_slices", 1)) is not int
                or not 1 <= settings.get("max_slices", 1) <= 8):
            raise ContractError("Incremental execution requires a full SHA and max_slices 1..8")
    tasks = plan.get("tasks", [])
    if "provenance" in plan or any("delegation" in task for task in tasks):
        raise ContractError("Only the scheduler can supply derived permissions")
    ids = [task["id"] for task in tasks]
    if not re.fullmatch(r"[A-Za-z0-9_-]+", plan.get("id", "")) or not tasks or len(ids) != len(set(ids)):
        raise ContractError("Invalid milestone or duplicate/empty tasks")
    by_id = {t["id"]: t for t in tasks}
    seen, visiting = set(), set()

    def visit(name: str) -> None:
        if name not in by_id or name in visiting:
            raise ContractError(f"Unknown or cyclic dependency: {name}")
        if name in seen:
            return
        visiting.add(name)
        t = by_id[name]
        if not re.fullmatch(r"[A-Za-z0-9_-]+", name) or not t.get("objective"):
            raise ContractError("Task needs a safe ID and objective")
        check_paths(t["allowed_paths"], t["allowed_paths"])
        count = t.get("candidate_count", 1)
        if type(count) is not int or not 1 <= count <= 4:
            raise ContractError("candidate_count must be 1..4")
        if not t["allowed_paths"] or not t["required_checks"]:
            raise ContractError("Allowed files and required checks must be nonempty")
        if any(not safe_path(p) for p in t.get("context_paths", [])):
            raise ContractError("Invalid context path")
        repairs = t.get("max_repairs", 3)
        repeats = t.get("same_failure_limit", 2)
        replans = t.get("max_replans", 0)
        if (not all(type(value) is int for value in (repairs, repeats, replans))
                or not 0 <= replans <= repairs <= 3 or not 1 <= repeats <= 2):
            raise ContractError("Retry budget exceeds initial policy")
        for dep in t.get("depends_on", []):
            visit(dep)
        visiting.remove(name)
        seen.add(name)

    for name in ids:
        visit(name)
    return plan


TRANSITIONS = {
    "READY": {"IMPLEMENTING", "BLOCKED"}, "IMPLEMENTING": {"VALIDATING", "BLOCKED"},
    "VALIDATING": {"REVIEWING", "REPAIRING", "BLOCKED"},
    "REVIEWING": {"VERIFIED", "REPAIRING", "BLOCKED"},
    "REPAIRING": {"READY", "BLOCKED"}, "BLOCKED": {"READY"},
    "VERIFIED": {"CHECKPOINTED", "BLOCKED"}, "CHECKPOINTED": set(),
}


class Store(AbstractContextManager):
    def __init__(self, path: Path, plan: dict):
        self.plan = plan
        self.db = sqlite3.connect(path)
        self.db.row_factory = sqlite3.Row
        self.db.executescript("""
            PRAGMA journal_mode=WAL;
            CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);
            CREATE TABLE IF NOT EXISTS tasks(id TEXT PRIMARY KEY, state TEXT NOT NULL,
                candidate TEXT, worktree TEXT, base TEXT, attempts INTEGER NOT NULL DEFAULT 0,
                revalidate INTEGER NOT NULL DEFAULT 0);
            CREATE TABLE IF NOT EXISTS events(seq INTEGER PRIMARY KEY, task TEXT,
                kind TEXT NOT NULL, payload TEXT NOT NULL, at TEXT DEFAULT CURRENT_TIMESTAMP);
        """)
        row = self.db.execute("SELECT value FROM meta WHERE key='plan_hash'").fetchone()
        if row and row[0] != digest(plan):
            self.db.close()
            raise ContractError("Plan changed: create a new state directory")
        with self.db:
            self.db.execute("INSERT OR IGNORE INTO meta VALUES('plan_hash',?)", (digest(plan),))
            self.db.execute("INSERT OR IGNORE INTO meta VALUES('instance',?)", (uuid.uuid4().hex,))
            for task in plan["tasks"]:
                self.db.execute("INSERT OR IGNORE INTO tasks(id,state) VALUES(?, 'READY')", (task["id"],))

    def __exit__(self, *args):
        self.db.close()

    def rows(self) -> list[dict]:
        return [dict(row) for row in self.db.execute("SELECT * FROM tasks ORDER BY id")]

    def event(self, task: str | None, kind: str, payload: object) -> None:
        self.db.execute("INSERT INTO events(task,kind,payload) VALUES(?,?,?)", (task, kind, json.dumps(payload)))

    def transition(self, task: str, state: str, *, failure: dict | None = None, **fields) -> None:
        with self.db:
            old = self.db.execute("SELECT state FROM tasks WHERE id=?", (task,)).fetchone()[0]
            if state not in TRANSITIONS[old]:
                raise ContractError(f"Illegal transition {old} -> {state}")
            if not set(fields) <= {"candidate", "worktree", "attempts", "base", "revalidate"}:
                raise ContractError("Unknown state fields")
            self.db.execute("UPDATE tasks SET state=? WHERE id=?", (state, task))
            for key, value in fields.items():
                self.db.execute(f"UPDATE tasks SET {key}=? WHERE id=?", (value, task))
            self.event(task, "transition", {"from": old, "to": state, **fields})
            if failure is not None:
                self.event(task, "failure", failure)
            if state == "VERIFIED" and "candidate" in fields and "worktree" in fields:
                self.event(task, "candidates", [{"sha": fields["candidate"], "tree": fields["worktree"]}])

    def ready(self) -> list[str]:
        states = {row["id"]: row["state"] for row in self.rows()}
        ready = [task["id"] for task in self.plan["tasks"] if states[task["id"]] == "READY"
                 and all(states[dep] == "CHECKPOINTED" for dep in task.get("depends_on", []))]
        last_failure = dict(self.db.execute("SELECT task,MAX(seq) FROM events WHERE kind='failure' GROUP BY task"))
        return sorted(ready, key=lambda name: last_failure.get(name, 0))

    def arbitration(self, name: str, ruling: dict) -> None:
        role = ruling["role"]
        before = {"B": "IMPLEMENTING", "C": "VALIDATING"}[role]
        approve = ruling["decision"] == "approve"
        after = "READY" if approve else "BLOCKED"
        with self.db:
            changed = self.db.execute("UPDATE tasks SET state=?, attempts=attempts-?, revalidate=? "
                                      "WHERE id=? AND state=? AND attempts>=?",
                                      (after, int(approve and role == "B"), int(role == "C"),
                                       name, before, int(approve and role == "B")))
            if changed.rowcount != 1:
                raise ContractError("Arbitration outside worker phase")
            self.event(name, "arbitration", ruling)
            self.event(name, "transition", {"from": before, "to": after, "cause": "arbitration"})

    def checkpoint(self, task: str, payload: dict) -> None:
        """Publish completion and its evidence pointer in one transaction."""
        with self.db:
            old = self.db.execute("SELECT state FROM tasks WHERE id=?", (task,)).fetchone()[0]
            if old != "VERIFIED":
                raise ContractError("Checkpoint requires VERIFIED")
            self.db.execute("UPDATE tasks SET state='CHECKPOINTED' WHERE id=?", (task,))
            self.event(task, "transition", {"from": old, "to": "CHECKPOINTED"})
            self.event(task, "checkpoint", payload)


def gate(required: list[str], checks: list[dict], review: dict, sha: str,
         policy_hash: str, directories: dict[str, Path]) -> bool:
    if (not required or review.get("candidate_sha") != sha or review.get("approved") is not True
            or not isinstance(review.get("findings"), list)
            or any(f.get("severity") not in ("low", "medium", "info") for f in review["findings"])):
        return False
    return checks_pass(required, checks, sha, policy_hash, directories)


def checks_pass(required: list[str], checks: list[dict], sha: str,
                policy_hash: str, directories: dict[str, Path]) -> bool:
    if not required or len({c.get("check_id") for c in checks}) != len(checks):
        return False
    by_id = {c.get("check_id"): c for c in checks}
    return all(name in by_id and by_id[name].get("status") == "PASS"
               and by_id[name].get("candidate_sha") == sha
               and by_id[name].get("policy_hash") == policy_hash
               and name in directories and verify_evidence(by_id[name], directories[name])
               for name in required)
