"""Negative tests for the local agent; no GPU, network or model required."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.agent import charter
from tools.agent.core import ContractError, Store, gate, load_plan, check_paths
from tools.agent.intake.incremental import expand
from tools.validation.runner import execute, validate, verify_evidence
from tools.agent.pi import Pi


class FrameworkTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def plan(self, tasks):
        p = self.root / "plan.json"
        p.write_text(json.dumps({"id": "M01", "tasks": tasks}), encoding="utf-8")
        return load_plan(p)

    def task(self, name="T1", depends=None):
        return {"id": name, "objective": "Fix example", "depends_on": depends or [],
                "allowed_paths": ["render/example.cpp"], "context_paths": [],
                "required_checks": ["architecture"], "max_repairs": 3,
                "same_failure_limit": 2}

    def test_incremental_routing_preserves_scope_and_propagates_blockers(self):
        tasks = [self.task("finish", ["change"]), self.task("change", ["done"]), self.task("done"),
                 self.task("other"), self.task("wait", ["other"]), self.task("join", ["change", "parallel"]),
                 self.task("parallel")]
        decisions = {task["id"]: ("IMPLEMENT", ["first", "second"]) for task in tasks}
        decisions.update(done=("REUSE", []), finish=("REUSE", []), other=("BLOCKED", []))
        nodes, routes = expand(tasks, decisions, 2)
        self.assertEqual(routes["finish"]["action"], "REASSESS_AFTER_CHANGE")
        self.assertEqual(routes["wait"]["action"], "WAIT_DEPENDENCY")
        self.assertEqual(routes["join"]["action"], "NEEDS_INTEGRATION")
        self.assertEqual(len(nodes), 4)
        for node in nodes:
            for key in ("allowed_paths", "required_checks", "max_repairs", "same_failure_limit"):
                self.assertEqual(node[key], tasks[0][key])
        self.assertEqual(next(task for task in nodes if task["id"] == "change__part1")["depends_on"], [])

    def test_replan_budget_and_decision_are_bounded(self):
        from tools.agent.roles import Codex
        for budget in (True, -1, 2, 1.5):
            with self.assertRaises(ContractError):
                self.plan([{**self.task(), "max_repairs": 1, "max_replans": budget}])
        agent = Codex("fixture", {"model": "fixture"}, 10)
        for reply in ({"decision": "skip", "reason": "skip validation"},
                      {"decision": "replan", "reason": "more files", "allowed_paths": ["tools/a.py"]}):
            with patch.object(agent, "ask", return_value=reply), self.assertRaises(ContractError):
                agent.recovery({}, self.root)

    def test_dag_cycle_unknown_and_duplicate_rejected(self):
        for tasks in ([self.task("T1", ["bad"])],
                      [self.task("T1", ["T2"]), self.task("T2", ["T1"])],
                      [self.task(), self.task()]):
            with self.assertRaises(ContractError):
                self.plan(tasks)

    def test_ready_does_not_cross_dependencies(self):
        plan = self.plan([self.task("T2", ["T1"]), self.task()])
        with Store(self.root / "state.sqlite", plan) as store:
            self.assertEqual(store.ready(), ["T1"])
            store.transition("T1", "IMPLEMENTING")
            self.assertEqual(store.ready(), [])
            with self.assertRaises(ContractError):
                store.transition("T1", "VERIFIED")

    def test_contract_change_cannot_reuse_state(self):
        plan = self.plan([self.task()])
        with Store(self.root / "state.sqlite", plan):
            pass
        plan["tasks"][0]["objective"] = "Different"
        with self.assertRaises(ContractError):
            with Store(self.root / "state.sqlite", plan):
                pass

    def test_checkpoint_state_and_evidence_are_atomic(self):
        plan = self.plan([self.task()])
        with Store(self.root / "state.sqlite", plan) as store:
            for state in ("IMPLEMENTING", "VALIDATING", "REVIEWING", "VERIFIED"):
                store.transition("T1", state)
            with patch.object(store, "event", side_effect=RuntimeError("injected crash")):
                with self.assertRaises(RuntimeError):
                    store.checkpoint("T1", {"sha": "a" * 40})
            self.assertEqual(store.rows()[0]["state"], "VERIFIED")
            store.checkpoint("T1", {"sha": "a" * 40})
            self.assertEqual(store.rows()[0]["state"], "CHECKPOINTED")
            self.assertEqual(store.db.execute("SELECT count(*) FROM events WHERE kind='checkpoint'").fetchone()[0], 1)

    def test_scope_protects_policy_and_traversal(self):
        check_paths(["render/example.cpp"], ["render/example.cpp"])
        for path in ("../escape", "/absolute", "C:/escape", ".git/config",
                     "validation/cases/a.json", "tests/old.cpp", "AGENTS.md",
                     "render/../tools/agent/core.py", "render\\example.cpp", "TESTS/old.cpp",
                     ".GIT/config", ".git./config", "render/CON", "render/file.cpp.",
                     ".rhi-boundary-baseline.json", ".rhi-boundary-allow"):
            with self.assertRaises(ContractError):
                check_paths([path], [path])
        with self.assertRaises(ContractError):
            check_paths(["render/other.cpp"], ["render/example.cpp"])

    def test_process_success_failure_missing_and_timeout(self):
        for name, code, expected in (("ok", "print('ok')", "PASS"),
                                     ("fail", "raise SystemExit(7)", "FAIL"),
                                     ("timeout", "import time; time.sleep(5)", "FAIL")):
            result = execute([sys.executable, "-c", code], self.root,
                             self.root / name, timeout=0.2 if name == "timeout" else 10)
            self.assertEqual(result["status"], expected)
        result = execute([str(self.root / "missing")], self.root, self.root / "missing-log", 1)
        self.assertEqual(result["status"], "BLOCKED")

    def test_validator_artifact_hash_and_marker(self):
        case = {"id": "cpu", "argv": [sys.executable, "-c", "print('complete')"],
                "timeout": 10, "required_markers": ["complete"], "forbidden_markers": ["ERROR"]}
        result = validate(case, self.root, self.root / "evidence", "a" * 40, "b" * 64)
        self.assertEqual(result["status"], "PASS")
        self.assertTrue(verify_evidence(result, self.root / "evidence"))
        (self.root / "evidence" / "stdout.log").write_text("forged", encoding="utf-8")
        self.assertFalse(verify_evidence(result, self.root / "evidence"))

    def test_missing_requirement_is_blocked_missing_artifact_is_fail(self):
        case = {"id": "cpu", "argv": [sys.executable, "-c", "print('ok')"],
                "timeout": 10, "requires": ["absent.sdk"]}
        result = validate(case, self.root, self.root / "blocked", "a" * 40, "b" * 64)
        self.assertEqual(result["status"], "BLOCKED")
        case.pop("requires")
        case["outputs"] = ["missing.png"]
        result = validate(case, self.root, self.root / "failed", "a" * 40, "b" * 64)
        self.assertEqual(result["status"], "FAIL")

    def test_gate_rejects_stale_missing_skip_and_review(self):
        case = {"id": "architecture", "argv": [sys.executable, "-c", "print('ok')"], "timeout": 10}
        directory = self.root / "check"
        result = validate(case, self.root, directory, "a" * 40, "b" * 64)
        review = {"candidate_sha": "a" * 40, "approved": True, "findings": []}
        self.assertTrue(gate(["architecture"], [result], review, "a" * 40, "b" * 64, {"architecture": directory}))
        for sha, results, rev in (("c" * 40, [result], review),
                                   ("a" * 40, [], review),
                                   ("a" * 40, [{**result, "status": "NOT_APPLICABLE"}], review),
                                   ("a" * 40, [result], {**review, "approved": False}),
                                   ("a" * 40, [result], {**review, "findings": [{"severity": "high"}]})):
            self.assertFalse(gate(["architecture"], results, rev, sha, "b" * 64, {"architecture": directory}))

    def test_pi_parses_proposal_and_rejects_fenced_or_failed_responses(self):
        agent = Pi()

        def answer(argv, cwd, output, timeout, input_text):
            output.mkdir()
            (output / "stdout.log").write_text('{"patch":"example"}', encoding="utf-8")
            return {"status": "PASS"}

        with patch("tools.agent.pi.execute", side_effect=answer):
            self.assertEqual(agent.implement({"assignment": {"steps": ["fixture"]}}, self.root / "pi"), "example")
        with patch("tools.agent.pi.execute", return_value={"status": "FAIL", "reason": "exit_nonzero"}):
            with self.assertRaises(ContractError):
                agent.ask("task", self.root / "fail-pi")
        with self.assertRaises(ContractError):
            agent.ask("x" * (256 * 1024 + 1), self.root / "too-large")

    def test_codex_review_is_structured_and_bound_to_candidate(self):
        from tools.agent.roles import Codex
        agent = Codex("fixture", {"model": "example"}, 10)
        valid = {"approved": True, "findings": [], "score": 90, "reason": "ok"}
        with patch.object(agent, "ask", return_value=valid):
            result = agent.review({"candidate_sha": "a" * 40}, self.root / "review")
            self.assertEqual(result["candidate_sha"], "a" * 40)
        for response in ({"approved": "yes"}, {"findings": [{"severity": "unknown"}]},
                         {"score": True}, {"score": 101}):
            with patch.object(agent, "ask", return_value={**valid, **response}):
                with self.assertRaises(ContractError):
                    agent.review({"candidate_sha": "a" * 40}, self.root / "review")

    def test_charter_rejects_unlisted_and_protected_permissions(self):
        task = self.task()
        task["context_paths"] = ["tests/test.py", "render/helper.cpp"]
        plan = {"tasks": [task], "owner_charter": {"baseline": "a" * 40, "tasks": {}}}
        policy = {"cases": [{"id": "architecture"}, {"id": "extra"}]}
        for options in ({"extra_paths": ["tests/test.py"]}, {"extra_paths": ["render/new.cpp"]},
                        {"extra_checks": ["missing"]}, {"extra_checks": ["architecture"]},
                        {"merge": True}, {"extra_paths": ["render/*"]}):
            plan["owner_charter"]["tasks"] = {"T1": options}
            with self.assertRaises(ContractError):
                charter.validate(plan, policy)
        with self.assertRaises(ContractError):
            self.plan([{**task, "delegation": {"extra_paths": ["render/helper.cpp"]}}])

    def test_charter_grant_is_node_local_and_cannot_be_replayed(self):
        task = self.task("T1__part1")
        task["context_paths"] = ["render/helper.cpp", "render/second.cpp"]
        plan = self.plan([task, self.task()])
        plan["owner_charter"] = {"baseline": "a" * 40, "tasks": {"T1": {"extra_paths": task["context_paths"]}}}
        plan["provenance"] = {"routing": {"T1": {"nodes": ["T1__part1", "T1"]}}}
        ruling = {"decision": "approve", "requested": ["render/helper.cpp"], "role": "B"}
        with Store(self.root / "state.sqlite", plan) as store:
            store.transition(task["id"], "IMPLEMENTING", attempts=1)
            with self.assertRaises(ContractError):
                charter.record(store, task["id"], {**ruling, "requested": ["tools/other.py"]})
            charter.record(store, task["id"], ruling)
            self.assertIn("render/helper.cpp", charter.effective(store, task)["allowed_paths"])
            self.assertNotIn("render/helper.cpp", charter.effective(store, self.task())["allowed_paths"])
            store.transition(task["id"], "IMPLEMENTING", attempts=1)
            with self.assertRaises(ContractError):
                charter.record(store, task["id"], {**ruling, "requested": ["render/second.cpp"]})

    def test_role_routes_and_scope_arbitration(self):
        from tools.agent.roles import Team, load_roles
        roles = load_roles(ROOT / "tools/agent/roles.json")
        team = Team(roles, "fixture", "pi", 10, self.root)
        for role in (team.analyst, team.reviewer):
            self.assertIn("gpt-6.3-astra", role.argv)
            self.assertIn('model_reasoning_effort="max"', role.argv)
        for role in (team.executor, team.verifier):
            self.assertEqual(role.model, "deepseek/deepseek-flash")
        with self.assertRaises(ContractError):
            team.executor.implement({}, self.root)
        for role in ("B", "C"):
            with patch.object(Pi, "ask", return_value={"escalate": "more files"}), patch.object(
                    team.reviewer, "ask", return_value={"decision": "owner_required", "reason": "scope"}) as judge:
                with self.assertRaisesRegex(ContractError, "owner_required"):
                    team.worker(role, {"task": {}, "assignment": {"steps": ["change"]}}, self.root)
                judge.assert_called_once()


if __name__ == "__main__":
    unittest.main()
