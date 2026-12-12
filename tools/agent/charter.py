"""Owner-scoped, additive grants for the current execution node only."""
import json
import re

from tools.agent.core import ContractError, Store, check_paths


PERMISSIONS = {"B": "extra_paths", "C": "extra_checks"}


class Ruling(ContractError):
    def __init__(self, payload: dict):
        self.payload = payload
        super().__init__(f"{payload['role']} arbitration: {payload['decision']}: {payload['reason']}")


def validate(plan: dict, policy: dict) -> None:
    if "owner_charter" not in plan:
        return
    charter = plan["owner_charter"]
    if (not isinstance(charter, dict) or set(charter) != {"baseline", "tasks"}
            or not isinstance(charter["baseline"], str)
            or not re.fullmatch(r"[0-9a-f]{40}(?:[0-9a-f]{24})?", charter["baseline"])
            or charter["baseline"] != plan.get("incremental", charter)["baseline"]
            or not isinstance(charter["tasks"], dict) or not charter["tasks"]):
        raise ContractError("Invalid owner charter or conflicting baseline")
    tasks = {task["id"]: task for task in plan["tasks"]}
    checks = {case["id"] for case in policy["cases"]}
    for name, permissions in charter["tasks"].items():
        if (name not in tasks or not isinstance(permissions, dict) or not permissions
                or not set(permissions) <= set(PERMISSIONS.values())):
            raise ContractError(f"Invalid owner delegation for {name}")
        task = tasks[name]
        for items in permissions.values():
            if (not isinstance(items, list) or not items or not all(isinstance(item, str) and item for item in items)
                    or len(set(items)) != len(items)):
                raise ContractError("Expected unique, explicit delegation items")
        paths = permissions.get("extra_paths", [])
        check_paths(paths, paths)
        if (not set(paths) <= set(task.get("context_paths", []))
                or set(paths).intersection(task["allowed_paths"])):
            raise ContractError("Extra writes must be read-only task context files")
        if not set(permissions.get("extra_checks", [])) <= checks.difference(task["required_checks"]):
            raise ContractError("Extra checks must be additional trusted policy IDs")


def history(store: Store, name: str) -> list:
    return [json.loads(row[0]) for row in store.db.execute(
        "SELECT payload FROM events WHERE task=? AND kind='arbitration' ORDER BY seq", (name,))]


def allowed(task: dict, role: str, requested: list) -> bool:
    options = task.get("delegation", {}).get(PERMISSIONS[role], [])
    return (isinstance(requested, list) and bool(requested)
            and all(isinstance(item, str) and item in options for item in requested)
            and len(set(requested)) == len(requested))


def effective(store: Store, task: dict) -> dict:
    name = task["id"]
    routes = store.plan.get("provenance", {}).get("routing", {})
    parent = next((key for key, route in routes.items() if name in route["nodes"]), name)
    options = store.plan.get("owner_charter", {}).get("tasks", {}).get(parent, {})
    result = dict(task)
    if options:
        result["delegation"] = dict(options)
    for ruling in history(store, name):
        if ruling["decision"] != "approve":
            continue
        role, items = ruling["role"], ruling["requested"]
        if not allowed(result, role, items):
            raise ContractError("Recorded grant exceeds owner charter")
        field = "allowed_paths" if role == "B" else "required_checks"
        result[field] = [*result[field], *items]
        del result["delegation"][PERMISSIONS[role]]
    return result


def record(store: Store, name: str, ruling: dict) -> None:
    original = next(task for task in store.plan["tasks"] if task["id"] == name)
    task = effective(store, original)
    if ruling["decision"] == "approve" and not allowed(task, ruling["role"], ruling["requested"]):
        raise ContractError("Cannot approve outside the owner charter")
    store.arbitration(name, ruling)
