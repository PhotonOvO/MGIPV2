"""Bounded repair decisions and dependency-aware recovery of local tasks."""
import json
from pathlib import Path

from tools.agent import charter
from tools.agent.core import Store
from tools.validation.runner import digest, preflight, write_json


def failures(store: Store, task: str) -> list[dict]:
    return [json.loads(row[0]) for row in store.db.execute(
        "SELECT payload FROM events WHERE task=? AND kind='failure' ORDER BY seq", (task,))]


def fingerprint(failure: list) -> str:
    normalized = []
    for item in failure:
        if "review" in item:
            review = item["review"]
            normalized.append({"review": review.get("findings") or review.get("reason")})
        else:
            normalized.append(item)
    return digest(normalized)


def record_failure(store: Store, task: dict, failure: list, run: Path, logs: dict, reviewer) -> None:
    name = task["id"]
    row = next(item for item in store.rows() if item["id"] == name)
    previous = failures(store, name)
    signature = fingerprint(failure)
    repeats = 1 + sum(item["fingerprint"] == signature for item in previous)
    repairs_left = task.get("max_repairs", 3) + 1 - row["attempts"]
    replans_left = task.get("max_replans", 0) - sum(item["decision"] == "replan" for item in previous)
    detail = {"fingerprint": signature, "failure": failure, "run": str(run), "logs": logs,
              "attempt": row["attempts"], "candidate": row["candidate"]}
    assignments = run / "assignments.json"
    if assignments.is_file():
        detail["assignments"] = json.loads(assignments.read_text(encoding="utf-8"))
    if any(item.get("status") == "BLOCKED" for item in failure):
        choice = {"decision": "environment", "reason": "Required validation unavailable"}
    elif repeats >= task.get("same_failure_limit", 2):
        choice = {"decision": "stop", "reason": "Repeated failure limit reached"}
    elif repairs_left <= 0:
        choice = {"decision": "stop", "reason": "Repair budget exhausted"}
    elif replans_left > 0:
        choice = reviewer.recovery({"task": task, "attempt": detail, "repairs_left": repairs_left,
                                    "replans_left": replans_left}, run / "recovery-session")
    else:
        choice = {"decision": "repair", "reason": "Normal repair within original budget"}
    detail.update(choice)
    write_json(run / "recovery.json", detail)
    blocked = choice["decision"] in ("stop", "environment")
    store.transition(name, "BLOCKED" if blocked else "REPAIRING", failure=detail,
                     revalidate=int(choice["decision"] == "environment"))
    if not blocked:
        store.transition(name, "READY")


def missing_checks(task: dict, policy: dict, root: Path) -> dict:
    return {case["id"]: missing for case in policy["cases"]
            if case["id"] in task["required_checks"] and (missing := preflight(case, root))}


def revisit_preflight(store: Store, policy: dict, root: Path) -> None:
    tasks = {task["id"]: task for task in store.plan["tasks"]}
    for row in store.rows():
        if row["state"] != "BLOCKED":
            continue
        name = row["id"]
        last = store.db.execute("SELECT kind FROM events WHERE task=? ORDER BY seq DESC LIMIT 1", (name,)).fetchone()
        if not last or last["kind"] != "preflight":
            continue
        task = charter.effective(store, tasks[name])
        tree = Path(row["worktree"]) if row["worktree"] else root
        if not missing_checks(task, policy, tree):
            store.transition(name, "READY")


def summary(store: Store, rows: list) -> dict:
    states = {row["id"]: row["state"] for row in rows}
    result = {}
    for task in store.plan["tasks"]:
        name = task["id"]
        waiting = [dep for dep in task.get("depends_on", []) if states[dep] != "CHECKPOINTED"]
        decisions = [{key: item[key] for key in ("attempt", "decision", "reason", "run")}
                     for item in failures(store, name)]
        if waiting or decisions or states[name] == "BLOCKED":
            detail = {"waiting_for": waiting, "decisions": decisions}
            if states[name] == "BLOCKED":
                event = store.db.execute("SELECT kind,payload FROM events WHERE task=? AND kind IN "
                                         "('failure','blocked','arbitration','preflight') ORDER BY seq DESC LIMIT 1",
                                         (name,)).fetchone()
                if event:
                    payload = json.loads(event["payload"])
                    detail["blocked_by"] = {"kind": event["kind"], "reason": payload.get("reason", payload)}
            result[name] = detail
    return result
