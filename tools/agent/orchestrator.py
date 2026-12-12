"""Serial local milestone orchestration. Run with python -m tools.agent.orchestrator."""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import sys
import uuid

from tools.agent.core import ContractError, ScopeError, Store, TRANSITIONS, checks_pass, gate, load_plan, safe_path
from tools.agent.intake.incremental import derive
from tools.agent.roles import Team, load_roles
from tools.agent import charter, recovery, workspace
from tools.validation.runner import contained, digest, file_hash, validate, write_json


@contextmanager
def lease(directory: Path):
    """OS lock releases on crash. Never delete/recreate the lock inode."""
    with (directory / "owner.lock").open("a+b") as lock:
        lock.seek(0)
        lock.write(b"0")
        lock.flush()
        lock.seek(0)
        try:
            if os.name == "nt":
                import msvcrt
                msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as error:
            raise ContractError("Another orchestrator owns this state directory") from error
        try:
            yield
        finally:
            lock.seek(0)
            if os.name == "nt":
                msvcrt.locking(lock.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                fcntl.flock(lock, fcntl.LOCK_UN)


def source_context(root: Path, task: dict) -> dict:
    paths = set(task["allowed_paths"] + task.get("context_paths", []))
    # Include nearest rules at every ancestor of every authorized/context file.
    for path in list(paths):
        for parent in (Path(path).parent, *Path(path).parent.parents):
            rule = (parent / "AGENTS.md").as_posix()
            if (root / rule).is_file():
                paths.add(rule)
    result = {}
    size = 0
    for path in sorted(paths):
        target = contained(root, path)
        if not target.exists():
            result[path] = None
            continue
        size += target.stat().st_size
        if size > 192 * 1024:
            raise ContractError("Source context exceeds 192 KiB; narrow task")
        result[path] = target.read_text(encoding="utf-8")
    return result


def load_policy(path: Path, plan: dict) -> dict:
    policy = json.loads(path.read_text(encoding="utf-8"))
    ids = [c["id"] for c in policy["cases"]]
    if len(ids) != len(set(ids)):
        raise ContractError("Duplicate case IDs")
    for case in policy["cases"]:
        if (not safe_path(case["id"]) or "/" in case["id"] or not case.get("argv")
                or not all(isinstance(p, str) for p in case["argv"])
                or not 0 < case.get("timeout", 0) <= 3600):
            raise ContractError("Invalid case")
    for task in plan["tasks"]:
        if not set(task["required_checks"]) <= set(ids):
            raise ContractError("Unknown required check")
    charter.validate(plan, policy)
    return policy


def attempt(store: Store, task: dict, root: Path, state: Path, policy: dict,
            binding: str, agent: Team, revalidate: bool = False) -> None:
    row = next(r for r in store.rows() if r["id"] == task["id"])
    revalidate = revalidate or bool(row["revalidate"])
    worktree = Path(row["worktree"]) if row["worktree"] else state / "worktrees" / task["id"]
    unavailable = recovery.missing_checks(task, policy, worktree if row["worktree"] else root)
    if unavailable:
        store.transition(task["id"], "IMPLEMENTING")
        store.transition(task["id"], "BLOCKED")
        with store.db:
            store.event(task["id"], "preflight", unavailable)
        return
    if not revalidate and row["attempts"] >= task.get("max_repairs", 3) + 1:
        store.transition(task["id"], "IMPLEMENTING")
        store.transition(task["id"], "BLOCKED")
        return
    name = task["id"]
    count = task.get("candidate_count", 1)
    deps = task.get("depends_on", [])
    if len(deps) > 1:
        raise ContractError("Integration merges need owner review")
    if not revalidate:
        agent.quota.wait("A")
    current = workspace.identity(root)
    baseline = store.plan.get("owner_charter", store.plan.get("incremental", {})).get("baseline")
    if baseline and current != baseline:
        raise ContractError("Baseline moved; refusing to dispatch against stale assessment")
    base = row["base"] or (next(item["candidate"] for item in store.rows() if item["id"] == deps[0])
                           if deps else current)
    if row["worktree"]:
        check_tree(worktree, row["candidate"] or base)
    run = state / "runs" / name / uuid.uuid4().hex
    run.mkdir(parents=True)
    write_json(run / "task.json", task)
    previous = recovery.failures(store, name)[-2:]
    replan = (not revalidate and bool(previous) and previous[-1]["decision"] == "replan"
              and previous[-1]["attempt"] == row["attempts"])
    if count > 1 and not revalidate:
        worktree = state / "worktrees" / name / run.name / "1"
    elif replan:
        worktree = state / "replans" / name / run.name
    create_tree = not row["worktree"] or replan or (count > 1 and not revalidate)
    store.transition(name, "IMPLEMENTING", base=base, worktree=str(worktree),
                     candidate=None if create_tree else row["candidate"],
                     attempts=row["attempts"] + int(not revalidate))
    if revalidate:
        candidates = [{"tree": str(worktree), "sha": row["candidate"]}]
        if count > 1:
            event = store.db.execute("SELECT payload FROM events WHERE task=? AND kind='candidates' "
                                     "ORDER BY seq DESC LIMIT 1", (name,)).fetchone()
            if not event:
                raise ContractError("Missing candidate set")
            candidates = json.loads(event[0])
    else:
        if create_tree:
            workspace.create(root, worktree, base)
        candidates = dispatch(agent, task, root, worktree, base, run, previous)
        with store.db:
            store.event(name, "candidates", candidates)
    store.transition(name, "VALIDATING", candidate=candidates[0]["sha"],
                     worktree=candidates[0]["tree"], revalidate=1)
    eligible, failures_seen, logs = verify_candidates(agent, task, root, base, candidates, run, policy, binding)
    if not eligible:
        recovery.record_failure(store, task, failures_seen, run, log_tails(logs), agent.reviewer)
        return
    store.transition(name, "REVIEWING")
    ranked = []
    for slot, tree, directories, evidence in eligible:
        sha, results = evidence["candidate_sha"], evidence["checks"]
        review = agent.reviewer.review({**evidence, "source": source_context(tree, task)}, slot / "review-session")
        write_json(slot / "review.json", review)
        manifest(slot, base, sha, binding, results, review)
        if gate(task["required_checks"], results, review, sha, binding, directories):
            ranked.append({"score": review["score"], "sha": sha, "tree": str(tree), "run": str(slot)})
        else:
            failures_seen.append({"review": review})
    if not ranked:
        recovery.record_failure(store, task, failures_seen, run, log_tails(logs), agent.reviewer)
        return
    ranked.sort(key=lambda option: option["score"], reverse=True)
    winner = ranked[0]
    sha = winner["sha"]
    check_tree(Path(winner["tree"]), sha)
    if baseline and workspace.identity(root) != current:
        raise ContractError("Baseline moved; refusing to checkpoint")
    store.transition(name, "VERIFIED", candidate=sha, worktree=winner["tree"])
    instance = store.db.execute("SELECT value FROM meta WHERE key='instance'").fetchone()[0]
    ref = f"refs/agent-checkpoints/{instance}/{name}"
    workspace.pin(root, ref, sha)
    store.checkpoint(name, {"sha": sha, "run": winner["run"], "ref": ref, "ranking": ranked,
                            "authority": digest(task),
                            "manifest_hash": file_hash(Path(winner["run"]) / "manifest.json")})
    recovery.revisit_preflight(store, policy, root)


def dispatch(agent: Team, task: dict, root: Path, worktree: Path, base: str,
             run: Path, previous: list) -> list:
    name = task["id"]
    count = task.get("candidate_count", 1)
    context = {"task": task, "source": source_context(worktree, task), "previous_failures": previous}
    plans = agent.analyst.analyze(context, run / "analyst")
    write_json(run / "assignments.json", plans)
    if previous and previous[-1]["decision"] == "replan" and plans == previous[-1].get("assignments"):
        raise ContractError("Replan repeated the failed assignment")
    proposals = []
    for index, assignment in enumerate(plans, 1):
        tree = worktree if index == 1 else worktree.parent / str(index)
        if index != 1:
            workspace.create(root, tree, base)
        slot = run / f"option-{index}" if count > 1 else run
        slot.mkdir(exist_ok=True)
        patch = agent.worker("B", {**context, "assignment": assignment}, slot)
        (slot / "proposal.patch").write_text(patch, encoding="utf-8")
        try:
            if count == 1:
                sha = workspace.patch_candidate(tree, patch, task["allowed_paths"], f"agent: {name}")
                return [{"tree": str(tree), "sha": sha}]
            workspace.inspect_patch(tree, patch, task["allowed_paths"])
        except ScopeError as error:
            agent.arbitrate("B", task, str(error), slot, error.requested)
            raise
        proposals.append((tree, patch))
    candidates = []
    for tree, patch in proposals:
        sha = workspace.patch_candidate(tree, patch, task["allowed_paths"], f"agent: {name}")
        candidates.append({"tree": str(tree), "sha": sha})
    return candidates


def verify_candidates(agent: Team, task: dict, root: Path, base: str, candidates: list,
                      run: Path, policy: dict, binding: str) -> tuple:
    count = task.get("candidate_count", 1)
    eligible, failures_seen, logs = [], [], {}
    for index, candidate in enumerate(candidates, 1):
        tree, sha = Path(candidate["tree"]), candidate["sha"]
        check_tree(tree, sha)
        slot = run / f"option-{index}" if count > 1 else run
        slot.mkdir(exist_ok=True)
        results, directories = [], {}
        for case in policy["cases"]:
            if case["id"] not in task["required_checks"]:
                continue
            directory = slot / case["id"]
            result = validate(case, tree, directory, sha, binding,
                              {"trusted_root": str(root), "build": str(slot / "build")})
            results.append(result)
            directories[case["id"]] = directory
            logs[f"{index}/{case['id']}"] = directory
        check_tree(tree, sha)
        failed = [result for result in results if result["status"] != "PASS"]
        if failed:
            failures_seen.extend({key: result[key] for key in ("check_id", "status", "reason", "exit_code")}
                                 for result in failed)
            manifest(slot, base, sha, binding, results, None)
            continue
        if not checks_pass(task["required_checks"], results, sha, binding, directories):
            raise ContractError("Invalid check evidence")
        evidence = {"task": task, "candidate_sha": sha, "checks": results,
                    "diff": workspace.git(tree, "diff", base, sha), "logs": log_tails(directories)}
        verification = agent.worker("C", evidence, slot)
        write_json(slot / "verification.json", verification)
        if verification.get("candidate_sha") != sha or verification.get("passed") is not True:
            failures_seen.append({"verification": verification["reason"]})
            manifest(slot, base, sha, binding, results, None)
            continue
        eligible.append((slot, tree, directories, {**evidence, "verification": verification}))
    return eligible, failures_seen, logs


def check_tree(tree: Path, sha: str) -> None:
    if not workspace.clean(tree) or workspace.identity(tree) != sha:
        raise ContractError("Dirty or unregistered worktree commit: inspect before resume")


def log_tails(directories: dict) -> dict:
    return {check: "\n".join(
        (directory / name).read_text(encoding="utf-8", errors="replace")[-4096:]
        for name in ("stdout.log", "stderr.log") if (directory / name).exists())
        for check, directory in directories.items()}


def manifest(run: Path, base: str, sha: str, binding: str, results: list, review: dict | None) -> None:
    write_json(run / "manifest.json", {"run_id": run.name, "base_sha": base, "candidate_sha": sha,
               "policy_hash": binding, "checks": results, "review": review,
               "artifacts": {p.relative_to(run).as_posix(): file_hash(p)
                             for p in run.rglob("*") if p.is_file() and not p.is_symlink()}})


def checkpoint_errors(store: Store, state: Path, root: Path) -> list[str]:
    errors = []
    binding = store.db.execute("SELECT value FROM meta WHERE key='binding'").fetchone()[0]
    tasks = {t["id"]: t for t in store.plan["tasks"]}
    for row in store.rows():
        if row["state"] != "CHECKPOINTED":
            continue
        try:
            event = store.db.execute("SELECT payload FROM events WHERE task=? AND kind='checkpoint' ORDER BY seq DESC LIMIT 1",
                                     (row["id"],)).fetchone()
            checkpoint = json.loads(event[0])
            task = charter.effective(store, tasks[row["id"]])
            if "owner_charter" in store.plan and checkpoint.get("authority") != digest(task):
                raise ContractError("Checkpoint authority changed")
            run = Path(checkpoint["run"])
            if not run.resolve().is_relative_to((state / "runs").resolve()):
                raise ValueError("Evidence outside owned run directory")
            evidence = json.loads((run / "manifest.json").read_text(encoding="utf-8"))
            verification = json.loads((run / "verification.json").read_text(encoding="utf-8"))
            if (file_hash(run / "manifest.json") != checkpoint["manifest_hash"]
                    or verification["passed"] is not True or verification["candidate_sha"] != row["candidate"]
                    or evidence["candidate_sha"] != row["candidate"] or evidence["policy_hash"] != binding
                    or workspace.git(root, "rev-parse", checkpoint["ref"]) != row["candidate"]
                    or not all(file_hash(contained(run, p)) == h for p, h in evidence["artifacts"].items())
                    or not gate(task["required_checks"], evidence["checks"], evidence["review"],
                                row["candidate"], binding, {c["check_id"]: run / c["check_id"] for c in evidence["checks"]})):
                errors.append(row["id"] + ": checkpoint evidence no longer valid")
        except (OSError, ValueError, KeyError, TypeError, ContractError):
            errors.append(row["id"] + ": checkpoint/evidence missing or invalid")
    return errors


def report(store: Store, state: Path, root: Path, provenance: dict | None = None) -> dict:
    rows = store.rows()
    rankings = {row["task"]: json.loads(row["payload"])["ranking"] for row in store.db.execute(
        "SELECT task,payload FROM events WHERE kind='checkpoint'")}
    errors = checkpoint_errors(store, state, root)
    baseline = store.plan.get("owner_charter", provenance or {}).get("baseline")
    if baseline and workspace.identity(root) != baseline:
        errors.append("Authorized baseline changed during execution")
    routing = provenance["routing"] if provenance else {}
    pending = {name: route["action"] for name, route in routing.items()
               if route["action"] not in ("REUSE", "IMPLEMENT")}
    complete = not pending and all(row["state"] == "CHECKPOINTED" for row in rows)
    result = {"milestone": store.plan["id"], "tasks": rows, "rankings": rankings,
              "local_gate": "FAIL" if errors else "PASS" if complete else "PENDING",
              "checkpoint_errors": errors,
              "full_milestone_gate": "PENDING", "user_acceptance": "Pending"}
    if provenance:
        result["incremental"] = provenance
    result["recovery"] = recovery.summary(store, rows)
    result["arbitrations"] = {row["id"]: decisions for row in rows
                              if (decisions := charter.history(store, row["id"]))}
    write_json(state / "report.json", result)
    lines = [f"# Milestone {store.plan['id']}", "", f"Local gate: {result['local_gate']}",
             "Full roadmap/platform gate: PENDING", "User acceptance: Pending", "",
             "| Task | State | Candidate |", "|---|---|---|"]
    lines += [f"| {r['id']} | {r['state']} | {r['candidate'] or '-'} |" for r in rows]
    if result["recovery"]:
        lines += ["", "## Recovery"]
        for name, detail in result["recovery"].items():
            lines += [f"- {name} #{item['attempt']}: {item['decision']} — {item['reason']}"
                      for item in detail["decisions"]]
            if detail["waiting_for"]:
                lines.append(f"- {name} waits for: {', '.join(detail['waiting_for'])}")
            if "blocked_by" in detail:
                lines.append(f"- {name} blocked: {detail['blocked_by']['reason']}")
    if result["arbitrations"]:
        lines += ["", "## D arbitration"]
        for name, decisions in result["arbitrations"].items():
            lines += [f"- {name} / {item['role']}: {item['decision']} — {item['reason']}" for item in decisions]
    if routing:
        lines += ["", "| Original task | Decision | Execution nodes |", "|---|---|---|"]
        lines += [f"| {name} | {route['action']} | {', '.join(route['nodes'])} |"
                  for name, route in routing.items()]
    lines += ["", "Evidence: runs/<task>/<run-id>/; events and attempt counts: state.sqlite.",
              "No merge or push performed. Resume conservatively reruns interrupted attempts."]
    lines += [f"Checkpoint issue: {error}" for error in errors]
    (state / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    return result


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["plan", "run", "resume", "status", "pause", "report"])
    parser.add_argument("--plan", type=Path, required=True)
    parser.add_argument("--policy", type=Path, required=True)
    parser.add_argument("--inventory", type=Path)
    parser.add_argument("--assessment", type=Path)
    parser.add_argument("--state", type=Path, required=True)
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--pi", default="pi")
    parser.add_argument("--codex", default="codex")
    parser.add_argument("--roles", type=Path, default=Path(__file__).with_name("roles.json"))
    parser.add_argument("--timeout", type=int, default=300)
    args = parser.parse_args(argv)
    try:
        plan, root, state = load_plan(args.plan), args.root.resolve(), args.state.resolve()
        policy = load_policy(args.policy, plan)
        roles = load_roles(args.roles)
        if state == root or (state.is_relative_to(root) and state.parts[len(root.parts)] != "out"):
            raise ContractError("State must be external to source or inside ignored out/")
        state.mkdir(parents=True, exist_ok=True)
        if args.action == "pause":
            (state / "pause.request").touch()
            print("Pause requested; the current task attempt will finish first.")
            return 0
        if "owner_charter" in plan and workspace.identity(root) != plan["owner_charter"]["baseline"]:
            raise ContractError("Owner charter baseline mismatch")
        if args.action == "status" and (state / "quota.json").is_file():
            quota = json.loads((state / "quota.json").read_text(encoding="utf-8"))
            if quota["state"] != "AVAILABLE":
                print(json.dumps({"quota": quota, "manual_pause": (state / "pause.request").exists()}, indent=2))
                return 0
        provenance = None
        if "incremental" in plan or args.inventory or args.assessment:
            if "incremental" not in plan or not args.inventory or not args.assessment:
                raise ContractError("Incremental execution requires owner settings, --inventory and --assessment")
            plan, provenance = derive(plan, policy, roles, workspace.identity(root),
                                      args.inventory.resolve(), args.assessment.resolve())
        with lease(state), Store(state / "state.sqlite", plan) as store:
            implementation = {str(p.relative_to(Path(__file__).parents[1])): file_hash(p)
                              for folder in (Path(__file__).parent, Path(__file__).parents[1] / "validation")
                              for p in folder.glob("*.py")}
            checker = root / "tools/check_rhi_boundary.py"
            if provenance:
                implementation["agent/intake/incremental.py"] = file_hash(
                    Path(__file__).parent / "intake" / "incremental.py")
            binding = digest({"plan": plan, "policy": policy, "base": workspace.identity(root),
                              "validator": implementation, "roles": roles,
                              "boundary_checker": file_hash(checker) if checker.exists() else None,
                              "ratchet": {p: file_hash(root / p) if (root / p).exists() else None
                                          for p in (".rhi-boundary-baseline.json", ".rhi-boundary-allow")}})
            old = store.db.execute("SELECT value FROM meta WHERE key='binding'").fetchone()
            if old and old[0] != binding:
                raise ContractError("Base/policy changed; start a new state directory")
            with store.db:
                store.db.execute("INSERT OR IGNORE INTO meta VALUES('binding',?)", (binding,))
            if provenance:
                write_json(state / "execution-graph.json", {**provenance, "tasks": plan["tasks"]})
            if args.action in ("run", "resume"):
                interrupted = set()
                invalid = checkpoint_errors(store, state, root)
                if invalid:
                    raise ContractError("Invalid prerequisite checkpoint: " + "; ".join(invalid))
                if plan.get("authorized") is not True:
                    raise ContractError("Milestone is a preview, not authorized for execution")
                if args.timeout <= 0 or args.timeout > 3600:
                    raise ContractError("Model timeout must be 1..3600 seconds")
                if args.action == "resume":
                    (state / "pause.request").unlink(missing_ok=True)
                    for row in store.rows():
                        if any(item["decision"] != "approve" for item in charter.history(store, row["id"])):
                            continue
                        if any(item["decision"] == "stop" for item in recovery.failures(store, row["id"])):
                            continue
                        if row["state"] in ("VALIDATING", "REVIEWING", "VERIFIED"):
                            interrupted.add(row["id"])
                        if row["state"] in ("IMPLEMENTING", "VALIDATING", "REVIEWING", "REPAIRING", "VERIFIED", "BLOCKED"):
                            if row["state"] != "BLOCKED":
                                store.transition(row["id"], "BLOCKED", revalidate=int(row["id"] in interrupted or row["revalidate"]))
                            store.transition(row["id"], "READY")
                if store.ready():
                    agent = Team(roles, args.codex, args.pi, args.timeout, state)
                while store.ready() and not (state / "pause.request").exists():
                    name = store.ready()[0]
                    task = next(t for t in plan["tasks"] if t["id"] == name)
                    task = charter.effective(store, task)
                    try:
                        attempt(store, task, root, state, policy, binding, agent, name in interrupted)
                        interrupted.discard(name)
                    except charter.Ruling as ruling:
                        charter.record(store, name, ruling.payload)
                        print(str(ruling), file=sys.stderr)
                    except (ContractError, OSError, ValueError) as error:
                        row = next(r for r in store.rows() if r["id"] == name)
                        if "BLOCKED" in TRANSITIONS[row["state"]]:
                            store.transition(name, "BLOCKED")
                        with store.db:
                            store.event(name, "blocked", {"reason": str(error)})
                        print(str(error), file=sys.stderr)
            result = report(store, state, root, provenance)
            print(json.dumps(result, indent=2))
            return 0 if args.action in ("plan", "status", "report") or result["local_gate"] == "PASS" else 2
    except (ContractError, OSError, ValueError, KeyError) as error:
        print(f"BLOCKED: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
