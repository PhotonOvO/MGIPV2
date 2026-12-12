"""Derive a bounded execution graph from an authorized baseline assessment."""
from graphlib import TopologicalSorter
import json
from pathlib import Path

from tools.agent.core import ContractError, gate
from tools.validation.runner import contained, digest, file_hash, verify_evidence


def read(path: Path) -> dict:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ContractError(f"Expected an object in {path}")
    return data


def decision(task: dict, entry: dict, run: Path, sha: str, binding: str) -> tuple[str, list]:
    if entry["status"] == "BLOCKED":
        return "BLOCKED", []
    path = run / "manifest.json"
    if file_hash(path) != entry["manifest_hash"]:
        raise ContractError("Assessment manifest changed")
    manifest = read(path)
    artifacts = manifest["artifacts"]
    if (manifest["base_sha"] != sha or manifest["candidate_sha"] != sha
            or manifest["policy_hash"] != binding or manifest["run_id"] != task["id"]
            or not {"task.json", "analysis.json"} <= artifacts.keys()
            or any(file_hash(contained(run, name)) != expected for name, expected in artifacts.items())):
        raise ContractError("Invalid assessment evidence")
    contract = read(run / "task.json")
    if any(contract.get(key) != value for key, value in task.items()):
        raise ContractError("Assessment task changed")
    analysis = read(run / "analysis.json")
    gaps = analysis["remaining"]
    if (entry["coverage"] != analysis["coverage"] or entry["remaining"] != gaps
            or not isinstance(gaps, list) or not all(isinstance(gap, str) and gap.strip() for gap in gaps)):
        raise ContractError("Assessment contradicts analyst output")
    checks = manifest["checks"]
    directories = {check["check_id"]: contained(run, check["check_id"]) for check in checks}
    if (set(directories) != set(task["required_checks"]) or len(directories) != len(checks)
            or any(check["candidate_sha"] != sha or check["policy_hash"] != binding
                   or not verify_evidence(check, directories[check["check_id"]]) for check in checks)):
        raise ContractError("Invalid baseline checks")
    if entry["status"] == "SKIP_RECOMMENDED":
        if not {"verification.json", "review.json"} <= artifacts.keys():
            raise ContractError("Missing C/D evidence")
        verification = read(run / "verification.json")
        review = read(run / "review.json")
        if (analysis["coverage"] != "complete" or not analysis["references"] or gaps
                or verification["passed"] is not True or verification["candidate_sha"] != sha
                or review != manifest["review"]
                or not gate(task["required_checks"], checks, review, sha, binding, directories)):
            raise ContractError("Baseline reuse denied")
        return "REUSE", []
    if (entry["status"] == "NOT_VERIFIED" and analysis["coverage"] in ("partial", "missing")
            and gaps and all(check["status"] in ("PASS", "FAIL") for check in checks)
            and any(check["status"] == "FAIL" for check in checks) and manifest["review"] is None):
        return "IMPLEMENT", gaps
    return "RECONCILE", []


def expand(tasks: list, decisions: dict, limit: int) -> tuple[list, dict]:
    by_id = {task["id"]: task for task in tasks}
    graph = {name: task.get("depends_on", []) for name, task in by_id.items()}
    occupied = {name.casefold() for name in by_id}
    if len(occupied) != len(tasks):
        raise ContractError("Ambiguous task IDs on case-insensitive filesystems")
    generated, routing = [], {}
    for name in TopologicalSorter(graph).static_order():
        task = by_id[name]
        action, gaps = decisions[name]
        parents = graph[name]
        pending = [parent for parent in parents if routing[parent]["action"] != "REUSE"]
        if any(routing[parent]["action"] != "IMPLEMENT" for parent in pending):
            action = "WAIT_DEPENDENCY"
        elif len(pending) > 1:
            action = "NEEDS_INTEGRATION"
        elif pending and action == "REUSE":
            action = "REASSESS_AFTER_CHANGE"
        route = routing[name] = {"action": action, "depends_on": parents, "nodes": []}
        if action != "IMPLEMENT":
            continue
        count = min(limit, len(gaps))
        for index in range(count):
            final = index == count - 1
            node = name if final else f"{name}__part{index + 1}"
            if not final and node.casefold() in occupied:
                raise ContractError(f"Generated ID collision: {node}")
            occupied.add(node.casefold())
            steps = gaps[index:] if final else [gaps[index]]
            objective = (task["objective"] + f"\nIncrement {index + 1}/{count}. "
                         "Preserve existing work. Within the original scope address only these gaps:\n"
                         + "\n".join(steps))
            generated.append({**task, "id": node, "objective": objective, "depends_on": pending})
            route["nodes"].append(node)
            pending = [node]
    return generated, routing


def derive(plan: dict, policy: dict, roles: dict, sha: str, inventory_path: Path,
           report_path: Path) -> tuple[dict, dict]:
    inventory, report = read(inventory_path), read(report_path)
    binding = digest({"inventory": inventory, "plan": plan, "policy": policy, "roles": roles})
    if (plan.get("authorized") is not True or plan["incremental"]["baseline"] != sha
            or inventory["baseline"] != sha or report["baseline"] != sha or report["binding"] != binding):
        raise ContractError("Incremental baseline or assessment binding mismatch")
    entries = {entry["id"]: entry for entry in report["tasks"]}
    if len(entries) != len(report["tasks"]) or set(entries) != {task["id"] for task in plan["tasks"]}:
        raise ContractError("Incomplete or duplicate assessment tasks")
    decisions = {}
    for task in plan["tasks"]:
        name = task["id"]
        run = contained(report_path.parent, "runs/" + name)
        decisions[name] = decision(task, entries[name], run, sha, binding)
    tasks, routing = expand(plan["tasks"], decisions, plan["incremental"].get("max_slices", 1))
    provenance = {"baseline": sha, "assessment_hash": digest(report), "routing": routing}
    return {**plan, "tasks": tasks, "provenance": provenance}, provenance
