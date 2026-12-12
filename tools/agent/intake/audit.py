"""Advisory inventory of a roadmap against a pinned Git commit and trusted local histories."""
import argparse
from collections import Counter, defaultdict
from contextlib import closing
import json
from pathlib import Path, PurePosixPath
import re
import sqlite3
import sys

from tools.agent import workspace
from tools.agent.core import ContractError, Store, load_plan
from tools.agent.orchestrator import checkpoint_errors
from tools.validation.runner import digest, file_hash, write_json


def parse(text: str) -> dict:
    tasks = {}
    phase = None
    fenced = False
    for number, line in enumerate(text.splitlines(), 1):
        if line.strip().startswith(("```", "~~~")):
            fenced = not fenced
            continue
        if fenced:
            continue
        if match := re.match(r"^###\s+Phase\s+(\d+)\b", line):
            phase = int(match[1])
        if not re.match(r"^\s*\|\s*[AB]\d{3}\s*\|", line):
            continue
        cells = [value.strip() for value in line.strip().strip("|").split("|", 2)]
        name = cells[0]
        if len(cells) != 3 or name in tasks or phase is None:
            raise ContractError(f"Duplicate or malformed roadmap item at line {number}")
        title = re.sub(r"^\[[ xX]\]\s*", "", cells[1])
        if not title or not cells[2]:
            raise ContractError(f"Missing objective or acceptance at line {number}")
        tasks[name] = {"id": name, "phase": phase, "line": number, "title": title,
                       "acceptance": cells[2]}
    if not tasks:
        raise ContractError("No Axxx/Bxxx task rows")
    return tasks


class History(Store):
    def __init__(self, plan: dict, connection: sqlite3.Connection):
        self.plan = plan
        self.db = connection


def history(root: Path, plan_path: Path, state: Path) -> list:
    plan = load_plan(plan_path)
    uri = (state / "state.sqlite").resolve().as_uri() + "?mode=ro"
    with closing(sqlite3.connect(uri, uri=True)) as connection:
        connection.row_factory = sqlite3.Row
        connection.execute("BEGIN")
        meta = dict(connection.execute("SELECT key,value FROM meta"))
        if meta.get("plan_hash") != digest(plan) or not meta.get("binding"):
            raise ContractError(f"History does not match contract: {state}")
        store = History(plan, connection)
        rows = store.rows()
        if {row["id"] for row in rows} != {task["id"] for task in plan["tasks"]}:
            raise ContractError("History task set mismatch")
        errors = checkpoint_errors(store, state, root)
        invalid = {message.split(":", 1)[0] for message in errors}
        records = []
        for row in rows:
            name = row["id"]
            record = {"id": name, "state": row["state"], "sha": row["candidate"],
                      "history": str(state), "binding": meta["binding"], "verified": False}
            if row["state"] == "CHECKPOINTED" and name not in invalid:
                entry = connection.execute("SELECT payload FROM events WHERE task=? AND kind='checkpoint' "
                                           "ORDER BY seq DESC LIMIT 1", (name,)).fetchone()
                checkpoint = json.loads(entry[0])
                expected = f"refs/agent-checkpoints/{meta['instance']}/{name}"
                record.update(ref=checkpoint["ref"], run=checkpoint["run"],
                              verified=plan.get("authorized") is True and checkpoint["ref"] == expected
                              and checkpoint["sha"] == row["candidate"])
            records.append(record)
        return records


def classify(records: list, baseline: str) -> str:
    verified = [item for item in records if item.get("verified")]
    if any(item["sha"] == baseline for item in verified):
        return "VERIFIED_LOCAL"
    if any(item["state"] == "CHECKPOINTED" and not item.get("verified") for item in records):
        return "CHECK_EVIDENCE"
    if verified:
        return "OTHER_SHA"
    if any(item["state"] == "BLOCKED" for item in records):
        return "BLOCKED"
    if any(item["sha"] for item in records):
        return "CANDIDATE"
    return "UNKNOWN"


def inventory(root: Path, revision: str, roadmap: Path, mapping: dict, records: list) -> dict:
    baseline = workspace.git(root, "rev-parse", "--verify", "--end-of-options", revision + "^{commit}")
    tasks = parse(roadmap.read_text(encoding="utf-8-sig"))
    if not isinstance(mapping, dict) or not mapping.keys() <= tasks.keys():
        raise ContractError("Invalid slice mapping or unknown roadmap ID")
    indexed = defaultdict(list)
    for record in records:
        indexed[record["id"]].append(record)
    files = defaultdict(list)
    for path in workspace.git(root, "ls-tree", "-r", "--name-only", "-z", baseline).split("\0"):
        source = PurePosixPath(path)
        if source.suffix in (".cpp", ".h", ".hpp", ".mm", ".slang", ".py") and len(source.stem) >= 5:
            files[source.stem].append(path)
    commits = defaultdict(list)
    for line in workspace.git(root, "log", "--format=%H %s", baseline).splitlines():
        for name in set(re.findall(r"\b[AB]\d{3}\b", line)):
            commits[name].append(line.split()[0])
    used = set()
    for name, item in tasks.items():
        slices = mapping.get(name, [name])
        if (not isinstance(slices, list) or not slices
                or not all(isinstance(key, str) and re.fullmatch(r"[A-Za-z0-9_-]+", key) for key in slices)
                or len(set(slices)) != len(slices) or used.intersection(slices)):
            raise ContractError(f"Invalid or duplicate slice IDs for {name}")
        used.update(slices)
        parts = [{"id": key, "status": classify(indexed[key], baseline), "records": indexed[key]}
                 for key in slices]
        statuses = {part["status"] for part in parts}
        status = next(iter(statuses)) if len(statuses) == 1 else "MIXED"
        tokens = set(re.findall(r"[a-zA-Z_][a-zA-Z_0-9]+", item["title"] + " " + item["acceptance"]))
        item.update(status=status, slices=parts, commits=commits[name],
                    source_hints=sorted(path for token in tokens for path in files.get(token, [])))
    return {"baseline": baseline, "revision": revision, "roadmap_hash": file_hash(roadmap),
            "counts": dict(Counter(item["status"] for item in tasks.values())),
            "tasks": list(tasks.values()), "unmapped": sorted(set(indexed) - used),
            "advisory_only": True}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--roadmap", type=Path, required=True)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--mapping", type=Path)
    parser.add_argument("--history", type=Path, nargs=2, action="append", default=[], metavar=("PLAN", "STATE"))
    parser.add_argument("--report", type=Path, action="append", default=[])
    args = parser.parse_args(argv)
    try:
        root, output = args.root.resolve(), args.output.resolve()
        if output == root or (output.is_relative_to(root) and not output.is_relative_to(root / "out")):
            raise ContractError("Output must be under out/ or external")
        records = []
        for plan, state in args.history:
            records.extend(history(root, plan, state.resolve()))
        for report in args.report:
            for row in json.loads(report.read_text(encoding="utf-8"))["tasks"]:
                records.append({"id": row["id"], "state": "REPORT_ONLY", "sha": row.get("candidate"),
                                "report": str(report)})
        mapping = json.loads(args.mapping.read_text(encoding="utf-8")) if args.mapping else {}
        result = inventory(root, args.revision, args.roadmap, mapping, records)
        output.mkdir(parents=True, exist_ok=False)
        write_json(output / "inventory.json", result)
        lines = ["# Roadmap intake", "", "Baseline: " + result["baseline"], "",
                 "Advisory only. UNKNOWN does not mean TODO. Source names are hints, not evidence.", "",
                 "| ID | Phase | Objective | Status | Source hints |", "|---|---|---|---|---|"]
        for task in result["tasks"]:
            lines.append(f"| {task['id']} | {task['phase']} | {task['title']} | {task['status']} | "
                         + ", ".join(task["source_hints"]) + " |")
        (output / "inventory.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
        print(json.dumps({key: result[key] for key in ("baseline", "counts", "unmapped")}))
        return 0
    except (ValueError, OSError, sqlite3.Error, KeyError, TypeError) as error:
        print(f"Intake blocked: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
