"""Assess existing implementations without dispatching B or publishing checkpoints."""
import argparse
import json
from pathlib import Path
import sys

from tools.agent import workspace
from tools.agent.core import ContractError, gate, load_plan
from tools.agent.orchestrator import check_tree, load_policy, manifest, source_context, verify_candidates
from tools.agent.roles import Team, load_roles
from tools.validation.runner import digest, file_hash, preflight, write_json


def inspect_source(team: Team, task: dict, source: dict, run: Path) -> dict:
    team.quota.wait("A")
    analysis = team.analyst.ask(
        'A: assess existing implementation, not a proposed patch. Use only the supplied files. '
        'Return {"coverage":"complete|partial|missing|unknown","reason":"...",'
        '"references":[{"file":"relative path","line":1}],"remaining":["specific gap"]}. '
        'Use unknown for insufficient context, cite implementation lines for complete or partial. '
        'Order remaining work by dependency. Group coupled changes: every increment must be able '
        'to pass the full original checks on its own. Never add unrelated work.',
        {"task": task, "source": source}, run / "analyst")
    coverage = analysis.get("coverage")
    references = analysis.get("references")
    remaining = analysis.get("remaining")
    if (coverage not in ("complete", "partial", "missing", "unknown")
            or not isinstance(analysis.get("reason"), str) or not analysis["reason"].strip()
            or not isinstance(references, list) or not isinstance(remaining, list)
            or not all(isinstance(gap, str) and gap.strip() for gap in remaining)
            or (coverage in ("complete", "partial") and not references)
            or (coverage == "complete" and remaining)
            or (coverage in ("partial", "missing") and not remaining)):
        raise ContractError("Invalid baseline assessment")
    for ref in references:
        if (not isinstance(ref, dict) or ref.get("file") not in task["allowed_paths"] + task.get("context_paths", [])
                or type(ref.get("line")) is not int
                or not 1 <= ref["line"] <= len((source.get(ref["file"]) or "").splitlines())):
            raise ContractError("Analyst cited a missing or unauthorized source line")
    write_json(run / "analysis.json", analysis)
    return analysis


def assess(team: Team, root: Path, tree: Path, sha: str, task: dict, policy: dict,
           binding: str, run: Path) -> dict:
    check_tree(tree, sha)
    missing = {case["id"]: issues for case in policy["cases"] if case["id"] in task["required_checks"]
               and (issues := preflight(case, tree))}
    if missing:
        return {"status": "BLOCKED", "missing": missing}
    source = source_context(tree, task)
    analysis = inspect_source(team, task, source, run)
    result = {"coverage": analysis["coverage"], "remaining": analysis["remaining"]}
    baseline_task = {**task, "candidate_count": 1, "baseline_source": source,
                     "assessment": "No patch expected. Independently check the existing source against "
                     "the objective and acceptance. Reject if any requirement is unproven."}
    eligible, failures, _ = verify_candidates(team, baseline_task, root, sha,
                                             [{"tree": str(tree), "sha": sha}], run, policy, binding)
    if not eligible:
        return {**result, "status": "NOT_VERIFIED", "failures": failures}
    slot, _, directories, evidence = eligible[0]
    review = team.reviewer.review(evidence, slot / "review-session")
    check_tree(tree, sha)
    write_json(run / "review.json", review)
    manifest(run, sha, sha, binding, evidence["checks"], review)
    approved = gate(task["required_checks"], evidence["checks"], review, sha, binding, directories)
    if approved and analysis["coverage"] == "complete":
        return {**result, "status": "SKIP_RECOMMENDED"}
    return {**result, "status": "RECONCILE" if approved else "REVIEW_REJECTED"}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--inventory", type=Path, required=True)
    parser.add_argument("--baseline", required=True)
    parser.add_argument("--plan", type=Path, required=True)
    parser.add_argument("--policy", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--roles", type=Path, default=Path(__file__).parents[1] / "roles.json")
    parser.add_argument("--codex", default="codex")
    parser.add_argument("--pi", default="pi")
    args = parser.parse_args(argv)
    try:
        root, output = args.root.resolve(), args.output.resolve()
        if output == root or (output.is_relative_to(root) and not output.is_relative_to(root / "out")):
            raise ContractError("Output must be under out/ or external")
        plan = load_plan(args.plan)
        if plan.get("authorized") is not True:
            raise ContractError("Assessment requires an authorized plan")
        policy, roles = load_policy(args.policy, plan), load_roles(args.roles)
        inventory = json.loads(args.inventory.read_text(encoding="utf-8"))
        sha = workspace.git(root, "rev-parse", "--verify", "--end-of-options", args.baseline + "^{commit}")
        if (sha != args.baseline or sha != inventory["baseline"]
                or plan.get("owner_charter", {}).get("baseline", sha) != sha
                or plan.get("incremental", {}).get("baseline", sha) != sha):
            raise ContractError("Supply the exact inventory baseline SHA")
        objectives = {}
        for item in inventory["tasks"]:
            for part in item["slices"]:
                if part["id"] in objectives:
                    raise ContractError("Ambiguous inventory slice")
                objectives[part["id"]] = {key: item[key] for key in ("id", "title", "acceptance")}
        if any(task["id"] not in objectives for task in plan["tasks"]):
            raise ContractError("Plan task missing from inventory slices")
        binding = digest({"inventory": inventory, "plan": plan, "policy": policy, "roles": roles})
        output.mkdir(parents=True, exist_ok=False)
        team = Team(roles, args.codex, args.pi, 300, output)
        tree = output / "baseline"
        workspace.create(root, tree, sha)
        report = {"baseline": sha, "binding": binding, "advisory_only": True, "tasks": []}
        for task in plan["tasks"]:
            name = task["id"]
            run = output / "runs" / name
            run.mkdir(parents=True)
            contract = {**task, "roadmap": objectives[name]}
            write_json(run / "task.json", contract)
            try:
                result = assess(team, root, tree, sha, contract, policy, binding, run)
            except (OSError, ValueError) as error:
                result = {"status": "BLOCKED", "reason": str(error)}
            if (run / "manifest.json").is_file():
                result["manifest_hash"] = file_hash(run / "manifest.json")
            report["tasks"].append({"id": name, **result})
            write_json(output / "assessment.json", report)
            if (output / "pause.request").exists():
                break
        print(json.dumps(report, ensure_ascii=False))
        return 0 if (len(report["tasks"]) == len(plan["tasks"])
                     and all(item["status"] == "SKIP_RECOMMENDED" for item in report["tasks"])) else 2
    except (OSError, ValueError, TypeError, KeyError) as error:
        print(f"Assessment blocked: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
