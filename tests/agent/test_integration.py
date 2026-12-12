"""Real Git/SQLite/filesystem integration with a deterministic fake model."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.agent import workspace
from tools.agent.core import ContractError, Store, load_plan
from tools.agent.intake.audit import history, inventory, parse
from tools.agent.intake.assess import main as assess_main
from tools.agent.orchestrator import main
from tools.agent.pi import FLAGS, command
from tools.validation.runner import digest, validate


def proposal(old, new, path="render/value.cpp"):
    return f"diff --git a/{path} b/{path}\n--- a/{path}\n+++ b/{path}\n@@ -1 +1 @@\n-{old}\n+{new}\n"


class FakeTeam:
    def __init__(self):
        self.analyst = self.reviewer = self
        self.quota = Mock()
        self.calls = 0
        self.reviews = []
        self.options = []
        self.verified = []

    def analyze(self, context, output):
        return [{"steps": [str(index)]} for index in range(context["task"].get("candidate_count", 1))]

    def worker(self, role, context, output):
        if role == "C":
            self.verified.append(context["candidate_sha"])
            return {"passed": "+good  " not in context["diff"], "reason": "checked",
                    "candidate_sha": context["candidate_sha"]}
        self.calls += 1
        if self.options:
            return proposal("old", self.options[int(context["assignment"]["steps"][0])])
        return proposal("old" if self.calls == 1 else "bad", "bad" if self.calls == 1 else "good")

    def review(self, context, output):
        self.reviews.append(context)
        return {"approved": True, "score": 90 if "+good " in context["diff"] else 70,
                "findings": [], "candidate_sha": context["candidate_sha"]}


class IntegrationTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.home = Path(self.temp.name)
        self.repo = self.home / "repo"
        self.repo.mkdir()
        workspace.git(self.repo, "init")
        workspace.git(self.repo, "config", "user.name", "Agent Test")
        workspace.git(self.repo, "config", "user.email", "agent@example.invalid")
        (self.repo / "render").mkdir()
        (self.repo / "render/value.cpp").write_text("old\n", encoding="utf-8")
        workspace.git(self.repo, "add", "render/value.cpp")
        workspace.git(self.repo, "commit", "-m", "fixture")
        self.base = workspace.identity(self.repo)
        self.task = {"id": "T1", "objective": "change old to good", "depends_on": [],
                     "allowed_paths": ["render/value.cpp"], "context_paths": [],
                     "required_checks": ["cpu"], "max_repairs": 3, "same_failure_limit": 2}
        self.plan = self.home / "plan.json"
        self.plan.write_text(json.dumps({"id": "TEST", "authorized": True, "tasks": [self.task]}), encoding="utf-8")
        self.policy = self.home / "policy.json"
        self.policy.write_text(json.dumps({"cases": [{"id": "cpu", "timeout": 10,
            "argv": [sys.executable, "-c", "from pathlib import Path; assert Path('render/value.cpp').read_text().strip() == 'good'"]}]}), encoding="utf-8")
        self.state = self.home / "state"

    def args(self, action):
        return [action, "--root", str(self.repo), "--state", str(self.state),
                "--plan", str(self.plan), "--policy", str(self.policy)]

    def assessment_args(self, sha):
        roadmap = self.home / "roadmap.md"
        roadmap.write_text("### Phase 2\n| A201 | [ ] value | must be good |\n")
        index = self.home / "inventory.json"
        index.write_text(json.dumps(inventory(self.repo, sha, roadmap, {"A201": ["T1"]}, [])))
        return ["--root", str(self.repo), "--plan", str(self.plan), "--policy", str(self.policy),
                "--baseline", sha, "--inventory", str(index), "--output", str(self.state)]

    def incremental_args(self, sha):
        plan = json.loads(self.plan.read_text())
        plan["incremental"] = {"baseline": sha, "max_slices": 2}
        self.plan.write_text(json.dumps(plan))
        return self.args("run") + ["--state", str(self.home / "execution"),
                                   "--inventory", str(self.home / "inventory.json"),
                                   "--assessment", str(self.state / "assessment.json")]

    def test_incremental_dispatch_reuses_candidates_across_slices_and_resume(self):
        args = self.incremental_args(self.base)
        with patch("tools.agent.intake.assess.Team") as factory:
            factory.return_value.analyst.ask.return_value = {
                "coverage": "missing", "reason": "old", "references": [],
                "remaining": ["replace old", "adjust whitespace", "check formatting"]}
            self.assertEqual(assess_main(self.assessment_args(self.base)), 2)
        team = FakeTeam()
        proposals = iter([proposal("old", "good"), proposal("good", "good ")])
        original = team.worker

        def worker(role, context, output):
            return next(proposals) if role == "B" else original(role, context, output)

        team.worker = worker
        with patch("tools.agent.orchestrator.Team", return_value=team):
            self.assertEqual(main(["plan", *args[1:]]), 0)
            self.assertEqual(main(args), 0)
            self.assertEqual(main(["resume", *args[1:]]), 0)
        self.assertEqual(len(team.verified), 2)
        self.assertEqual(workspace.git(self.repo, "rev-parse", team.verified[1] + "^"), team.verified[0])
        nodes = json.loads((self.home / "execution/execution-graph.json").read_text())["tasks"]
        self.assertEqual(nodes[1]["depends_on"], ["T1__part1"])
        self.assertIn("check formatting", nodes[1]["objective"])
        self.assertNotIn("check formatting", nodes[0]["objective"])
        self.assertEqual(workspace.identity(self.repo), self.base)

    def test_incremental_head_change_during_quota_wait_blocks_dispatch(self):
        args = self.incremental_args(self.base)
        with patch("tools.agent.intake.assess.Team") as factory:
            factory.return_value.analyst.ask.return_value = {
                "coverage": "partial", "reason": "old", "references": [{"file": "render/value.cpp", "line": 1}],
                "remaining": ["replace old"]}
            self.assertEqual(assess_main(self.assessment_args(self.base)), 2)
        with patch("tools.agent.orchestrator.Team") as factory:
            team = factory.return_value
            team.quota.wait.side_effect = lambda role: workspace.patch_candidate(
                self.repo, proposal("old", "new"), self.task["allowed_paths"], "external change")
            self.assertEqual(main(args), 2)
            team.analyst.analyze.assert_not_called()
            team.worker.assert_not_called()
        summary = json.loads((self.home / "execution/report.json").read_text())
        self.assertEqual(summary["local_gate"], "FAIL")

    def test_baseline_assessment_never_dispatches_or_checkpoints(self):
        sha = workspace.patch_candidate(self.repo, proposal("old", "good"), self.task["allowed_paths"], "fixture")
        args = self.incremental_args(sha)
        analysis = {"coverage": "complete", "reason": "present", "remaining": [],
                    "references": [{"file": "render/value.cpp", "line": 1}]}
        with patch("tools.agent.intake.assess.Team") as factory:
            team = factory.return_value
            team.analyst.ask.return_value = analysis
            team.worker.return_value = {"passed": True, "reason": "ok", "candidate_sha": sha}
            team.reviewer.review.return_value = {"approved": True, "score": 95, "candidate_sha": sha,
                                                 "findings": [], "reason": "ok"}
            self.assertEqual(assess_main(self.assessment_args(sha)), 0)
            team.worker.assert_called_once()
            self.assertEqual(team.worker.call_args.args[0], "C")
            self.assertEqual(team.worker.call_args.args[1]["task"]["baseline_source"]["render/value.cpp"].strip(),
                             "good")
            team.reviewer.review.assert_called_once()
        report = json.loads((self.state / "assessment.json").read_text())
        self.assertEqual(report["tasks"][0]["status"], "SKIP_RECOMMENDED")
        with patch("tools.agent.orchestrator.Team") as factory:
            self.assertEqual(main(args), 0)
            summary = json.loads((self.home / "execution/report.json").read_text())
            self.assertEqual(summary["incremental"]["routing"]["T1"]["action"], "REUSE")
            self.assertEqual(summary["tasks"], [])
            (self.state / "runs/T1/verification.json").write_text("{}")
            self.assertEqual(main(["resume", *args[1:]]), 2)
            factory.assert_not_called()
        self.assertEqual(workspace.git(self.repo, "for-each-ref", "refs/agent-checkpoints"), "")
        self.assertEqual(workspace.identity(self.repo), sha)

    def test_analyst_cannot_override_failed_baseline_check(self):
        args = self.incremental_args(self.base)
        with patch("tools.agent.intake.assess.Team") as factory:
            team = factory.return_value
            team.analyst.ask.return_value = {"coverage": "complete", "reason": "claims present", "remaining": [],
                                            "references": [{"file": "render/value.cpp", "line": 1}]}
            self.assertEqual(assess_main(self.assessment_args(self.base)), 2)
            team.worker.assert_not_called()
            team.reviewer.review.assert_not_called()
        report = json.loads((self.state / "assessment.json").read_text())
        self.assertEqual(report["tasks"][0]["status"], "NOT_VERIFIED")
        with patch("tools.agent.orchestrator.Team") as factory:
            self.assertEqual(main(args), 2)
            summary = json.loads((self.home / "execution/report.json").read_text())
            self.assertEqual(summary["local_gate"], "PENDING")
            report["tasks"][0]["status"] = "SKIP_RECOMMENDED"
            (self.state / "assessment.json").write_text(json.dumps(report))
            self.assertEqual(main(["resume", *args[1:]]), 2)
            factory.assert_not_called()

    def test_assessment_requires_authorization_and_exact_sha(self):
        args = self.assessment_args(self.base)
        with patch("tools.agent.intake.assess.Team") as factory:
            self.assertEqual(assess_main(args + ["--baseline", "HEAD"]), 2)
            self.plan.write_text(json.dumps({"id": "TEST", "authorized": False, "tasks": [self.task]}))
            self.assertEqual(assess_main(args), 2)
            factory.assert_not_called()
        self.assertFalse(self.state.exists())

    def test_intake_verifies_slices_only_on_the_exact_commit(self):
        roadmap = self.home / "roadmap.md"
        roadmap.write_text("### Phase 2\n| A201 | [x] value | check |\n| A202 | [ ] extra | check |\n")
        with patch("tools.agent.orchestrator.Team", return_value=FakeTeam()):
            self.assertEqual(main(self.args("run")), 0)
        records = history(self.repo, self.plan, self.state)
        sha = records[0]["sha"]
        mapping = {"A201": ["T1", "T2"]}
        result = inventory(self.repo, sha, roadmap, mapping, records)
        self.assertEqual(result["counts"], {"MIXED": 1, "UNKNOWN": 1})
        task = result["tasks"][0]
        self.assertEqual(task["slices"][0]["status"], "VERIFIED_LOCAL")
        self.assertEqual(task["slices"][1]["status"], "UNKNOWN")
        self.assertEqual(task["source_hints"], ["render/value.cpp"])
        other = inventory(self.repo, self.base, roadmap, {"A201": ["T1"]}, records)
        self.assertEqual(other["tasks"][0]["status"], "OTHER_SHA")
        self.assertEqual(workspace.identity(self.repo), self.base)
        (Path(records[0]["run"]) / "verification.json").write_text("{}")
        changed = history(self.repo, self.plan, self.state)
        self.assertEqual(inventory(self.repo, sha, roadmap, {"A201": ["T1"]}, changed)
                         ["tasks"][0]["status"], "CHECK_EVIDENCE")

    def test_intake_ignores_marks_and_rejects_duplicate_ids(self):
        text = "### Phase 0\n| A001 | [x] already | check |\n"
        self.assertEqual(parse(text), parse(text.replace("[x]", "[ ]")))
        with self.assertRaises(ContractError):
            parse(text + text)
        roadmap = self.home / "roadmap.md"
        roadmap.write_text(text)
        result = inventory(self.repo, self.base, roadmap, {},
                           [{"id": "A001", "state": "REPORT_ONLY", "sha": self.base}])
        self.assertEqual(result["counts"], {"CANDIDATE": 1})
        with self.assertRaises(ContractError):
            inventory(self.repo, self.base, roadmap, {"A001": ["T1", "T1"]}, [])

    def configure_charter(self):
        self.task.update(context_paths=["render/helper.cpp"], max_repairs=0)
        charter = {"baseline": self.base, "tasks": {"T1": {
            "extra_paths": ["render/helper.cpp"], "extra_checks": ["helper"]}}}
        self.plan.write_text(json.dumps({"id": "TEST", "authorized": True, "tasks": [self.task],
                                         "owner_charter": charter}))
        policy = json.loads(self.policy.read_text())
        policy["cases"].append({"id": "helper", "timeout": 10, "argv": [
            sys.executable, "-c", "from pathlib import Path; assert Path('render/helper.cpp').is_file()"]})
        self.policy.write_text(json.dumps(policy))

    def test_charter_reassigns_b_and_revalidates_same_candidate_for_c(self):
        self.configure_charter()
        assignment = {"assignments": [{"steps": ["fix"]}]}
        approval = {"decision": "approve", "reason": "necessary"}
        patch_text = (proposal("old", "good") + "diff --git a/render/helper.cpp b/render/helper.cpp\n"
                      "new file mode 100644\n--- /dev/null\n+++ b/render/helper.cpp\n@@ -0,0 +1 @@\n+helper\n")
        verifier = {"passed": True, "reason": "both passed"}
        review = {"approved": True, "score": 90, "reason": "ok", "findings": []}
        with patch("tools.agent.roles.Codex.ask", side_effect=[
                assignment, approval, assignment, approval, review]) as codex, patch(
                "tools.agent.pi.Pi.ask", side_effect=[{"patch": patch_text}, {"patch": patch_text},
                    {"escalate": "helper check", "requested": ["helper"]}, verifier]) as pi, patch(
                "tools.agent.quota.Quota.wait"):
            self.assertEqual(main(self.args("run")), 0)
            self.assertEqual(main(self.args("resume")), 0)
        self.assertEqual(codex.call_count, 5)
        self.assertEqual(pi.call_count, 4)
        self.assertEqual(codex.call_args_list[0].args[1]["task"]["allowed_paths"], ["render/value.cpp"])
        self.assertIn("render/helper.cpp", codex.call_args_list[2].args[1]["task"]["allowed_paths"])
        context = codex.call_args_list[-1].args[1]
        self.assertEqual([result["check_id"] for result in context["checks"]], ["cpu", "helper"])
        self.assertIn(context["candidate_sha"], pi.call_args_list[2].args[0])
        report = json.loads((self.state / "report.json").read_text())
        self.assertEqual(report["tasks"][0]["attempts"], 1)
        self.assertEqual([item["role"] for item in report["arbitrations"]["T1"]], ["B", "C"])
        self.assertFalse((self.repo / "render/helper.cpp").exists())

    def test_owner_required_survives_resume(self):
        self.configure_charter()
        with patch("tools.agent.roles.Codex.ask", side_effect=[
                {"assignments": [{"steps": ["fix"]}]},
                {"decision": "owner_required", "reason": "outside contract"}]), patch(
                "tools.agent.pi.Pi.ask", return_value={"escalate": "scope", "requested": ["tests/test.cpp"]}) as pi, patch(
                "tools.agent.quota.Quota.wait"):
            self.assertEqual(main(self.args("run")), 2)
            self.assertEqual(main(self.args("resume")), 2)
        pi.assert_called_once()
        report = json.loads((self.state / "report.json").read_text())
        self.assertEqual(report["arbitrations"]["T1"][0]["decision"], "owner_required")

    def test_hybrid_dispatch_and_verification_transcript(self):
        invocations = []
        answers = iter([{"assignments": [{"steps": ["replace old"]}]},
                        {"patch": proposal("old", "good")},
                        {"passed": True, "reason": "assertion passed"},
                        {"poll_seconds": 300},
                        {"approved": True, "score": 92, "reason": "minimal", "findings": []}])

        def respond(argv, cwd, output, timeout, input_text):
            invocations.append((argv[argv.index("--model") + 1], input_text))
            output.mkdir()
            (output / "stdout.log").write_text(json.dumps(next(answers)), encoding="utf-8")
            return {"status": "PASS"}

        available = {"5h": {"remaining": 90}, "week": {"remaining": 80}}
        low = {**available, "week": {"remaining": 5, "reset": None}}

        def waiting(seconds):
            self.assertEqual(seconds, 300)
            self.assertEqual(len(invocations), 4)
            self.assertTrue(list(self.state.glob("runs/T1/*/verification.json")))
            self.assertFalse(list(self.state.glob("runs/T1/*/review.json")))
            self.assertEqual(main(self.args("status")), 0)

        with patch("tools.agent.quota.read_limits", side_effect=[available, low, available]), patch(
                "tools.agent.quota.Quota.sleep", side_effect=waiting), patch(
                "tools.agent.roles.execute", side_effect=respond), patch(
                "tools.agent.pi.execute", side_effect=respond):
            self.assertEqual(main(self.args("run") + ["--codex", "mock-codex", "--pi", "mock-pi"]), 0)
        self.assertEqual([model for model, prompt in invocations],
                         ["gpt-6.3-astra", *(["deepseek/deepseek-flash"] * 3), "gpt-6.3-astra"])
        self.assertIn("replace old", invocations[1][1])
        self.assertIn("Arm a quota", invocations[3][1])
        self.assertNotIn("render/value.cpp", invocations[3][1])
        self.assertIn("assertion passed", invocations[4][1])
        self.assertNotIn("replace old", invocations[4][1])
        next(self.state.glob("runs/T1/*/verification.json")).write_text("{}")
        self.assertEqual(main(self.args("resume")), 2)

    def test_only_verified_alternatives_compete(self):
        self.task["candidate_count"] = 4
        self.plan.write_text(json.dumps({"id": "TEST", "authorized": True, "tasks": [self.task]}))
        fake = FakeTeam()
        fake.options = ["bad", "good", "good ", "good  "]
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("run")), 0)
        self.assertEqual(len(fake.verified), 3)
        self.assertEqual(len(fake.reviews), 2)
        with Store(self.state / "state.sqlite", load_plan(self.plan)) as store:
            self.assertEqual(store.rows()[0]["candidate"], fake.verified[1])
        self.assertEqual(workspace.identity(self.repo), self.base)

    def test_resume_after_pin_only_rechecks_winner(self):
        self.task["candidate_count"] = 2
        self.plan.write_text(json.dumps({"id": "TEST", "authorized": True, "tasks": [self.task]}))
        fake = FakeTeam()
        fake.options = ["good", "good "]
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            with patch.object(Store, "checkpoint", side_effect=OSError("interrupted")):
                self.assertEqual(main(self.args("run")), 2)
            self.assertEqual(main(self.args("resume")), 0)
        self.assertEqual(fake.calls, 2)
        self.assertEqual(len(fake.verified), 3)
        self.assertEqual(fake.verified[2], fake.verified[1])

    def test_replan_uses_fresh_base_and_yields_to_independent_work(self):
        self.task["max_replans"] = 1
        other = {**self.task, "id": "independent"}
        self.plan.write_text(json.dumps({"id": "TEST", "authorized": True, "tasks": [self.task, other]}))
        fake = FakeTeam()
        fake.recovery = Mock(return_value={"decision": "replan", "reason": "wrong value"})
        order = []

        def analyze(context, output):
            self.assertEqual(context["source"]["render/value.cpp"].strip(), "old")
            order.append(context["task"]["id"])
            if context["previous_failures"]:
                self.assertEqual(context["previous_failures"][0]["reason"], "wrong value")
                return [{"steps": ["different strategy"]}]
            return [{"steps": ["original strategy"]}]

        fake.analyze = analyze
        fake.options = ["bad"]
        worker = fake.worker

        def execute(role, context, output):
            if role == "B":
                return proposal("old", "bad" if len(order) == 1 else "good")
            return worker(role, context, output)

        fake.worker = execute
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("run")), 0)
            self.assertEqual(main(self.args("resume")), 0)
        self.assertEqual(order, ["T1", "independent", "T1"])
        fake.recovery.assert_called_once()
        self.assertEqual((self.state / "worktrees/T1/render/value.cpp").read_text().strip(), "bad")
        report = json.loads((self.state / "report.json").read_text())
        final = next(row for row in report["tasks"] if row["id"] == "T1")
        self.assertEqual(final["attempts"], 2)
        self.assertEqual(workspace.git(self.repo, "rev-parse", final["candidate"] + "^"), self.base)
        self.assertEqual(report["recovery"]["T1"]["decisions"][0]["decision"], "replan")

    def test_stop_is_sticky_and_does_not_block_independent_work(self):
        self.task["max_replans"] = 1
        tasks = [self.task, {**self.task, "id": "child", "depends_on": ["T1"]}, {**self.task, "id": "other"}]
        self.plan.write_text(json.dumps({"id": "TEST", "authorized": True, "tasks": tasks}))
        fake = FakeTeam()
        fake.options = ["bad"]

        def stop(context, output):
            fake.options = ["good"]
            return {"decision": "stop", "reason": "needs owner"}

        fake.recovery = stop
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("run")), 2)
            self.assertEqual(main(self.args("resume")), 2)
        self.assertEqual(fake.calls, 2)
        report = json.loads((self.state / "report.json").read_text())
        self.assertEqual(report["recovery"]["child"]["waiting_for"], ["T1"])
        self.assertEqual(report["recovery"]["T1"]["blocked_by"]["reason"], "needs owner")
        self.assertEqual({row["id"]: row["state"] for row in report["tasks"]},
                         {"T1": "BLOCKED", "child": "READY", "other": "CHECKPOINTED"})

    def test_repeated_failure_cannot_be_resumed_past_budget(self):
        fake = FakeTeam()
        fake.worker = Mock(side_effect=[proposal("old", "bad"), proposal("bad", "worse")])
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("run")), 2)
            self.assertEqual(main(self.args("resume")), 2)
        self.assertEqual(fake.worker.call_count, 2)
        report = json.loads((self.state / "report.json").read_text())
        self.assertEqual(report["recovery"]["T1"]["blocked_by"]["reason"], "Repeated failure limit reached")

    def test_revisit_preflight_after_independent_checkpoint(self):
        tasks = [self.task, {**self.task, "id": "other"}]
        self.plan.write_text(json.dumps({"id": "TEST", "authorized": True, "tasks": tasks}))
        fake = FakeTeam()
        fake.options = ["good"]
        with patch("tools.agent.orchestrator.Team", return_value=fake), patch(
                "tools.agent.recovery.preflight", side_effect=[["missing tool"], [], [], []]):
            self.assertEqual(main(self.args("run")), 0)
        self.assertEqual([review["task"]["id"] for review in fake.reviews], ["other", "T1"])
        self.assertEqual(fake.calls, 2)

    def test_real_git_repair_review_checkpoint_and_no_merge(self):
        fake = FakeTeam()
        # Preserve unrelated dirty user files in the source checkout.
        (self.repo / "user.txt").write_text("keep", encoding="utf-8")
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("run")), 0)
            self.assertEqual(main(self.args("resume")), 0)
        self.assertEqual(fake.calls, 2)
        self.assertEqual(len(fake.reviews), 1)
        self.assertIn("-old", fake.reviews[0]["diff"])
        self.assertIn("+good", fake.reviews[0]["diff"])
        self.assertEqual(workspace.identity(self.repo), self.base)
        self.assertEqual((self.repo / "user.txt").read_text(), "keep")
        with Store(self.state / "state.sqlite", load_plan(self.plan)) as store:
            self.assertEqual(store.rows()[0]["state"], "CHECKPOINTED")
            self.assertEqual(store.rows()[0]["attempts"], 2)
        manifests = list(self.state.glob("runs/T1/*/manifest.json"))
        self.assertEqual(len(manifests), 2)

    def test_interrupted_validation_resumes_same_sha_without_model_write(self):
        self.assertEqual(main(self.args("plan")), 0)
        wt = self.state / "worktrees/T1"
        workspace.create(self.repo, wt, self.base)
        sha = workspace.patch_candidate(wt, proposal("old", "good"), self.task["allowed_paths"], "candidate")
        with Store(self.state / "state.sqlite", load_plan(self.plan)) as store:
            store.transition("T1", "IMPLEMENTING", base=self.base, worktree=str(wt), attempts=1)
            store.transition("T1", "VALIDATING", candidate=sha)
        fake = FakeTeam()
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("resume")), 0)
        self.assertEqual(fake.calls, 0)
        with Store(self.state / "state.sqlite", load_plan(self.plan)) as store:
            self.assertEqual(store.rows()[0]["candidate"], sha)
            self.assertEqual(store.rows()[0]["attempts"], 1)

    def test_out_of_scope_patch_never_applied(self):
        with self.assertRaises(ContractError):
            workspace.patch_candidate(self.repo, proposal("old", "bad", "tests/old.cpp"), ["render/value.cpp"], "bad")
        self.assertEqual(workspace.identity(self.repo), self.base)
        self.assertTrue(workspace.clean(self.repo))

    def test_unregistered_commit_blocks_resume_without_model_call(self):
        self.assertEqual(main(self.args("plan")), 0)
        wt = self.state / "worktrees/T1"
        workspace.create(self.repo, wt, self.base)
        with Store(self.state / "state.sqlite", load_plan(self.plan)) as store:
            store.transition("T1", "IMPLEMENTING", base=self.base, worktree=str(wt), attempts=1)
        workspace.patch_candidate(wt, proposal("old", "good"), self.task["allowed_paths"], "unregistered")
        fake = FakeTeam()
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("resume")), 2)
        self.assertEqual(fake.calls, 0)

    def test_checkpoint_ref_cannot_be_overwritten(self):
        ref = "refs/agent-checkpoints/test/T1"
        workspace.pin(self.repo, ref, self.base)
        sha = workspace.patch_candidate(self.repo, proposal("old", "good"), self.task["allowed_paths"], "new")
        with self.assertRaises(ContractError):
            workspace.pin(self.repo, ref, sha)

    def test_verified_crash_revalidates_same_commit(self):
        self.assertEqual(main(self.args("plan")), 0)
        wt = self.state / "worktrees/T1"
        workspace.create(self.repo, wt, self.base)
        sha = workspace.patch_candidate(wt, proposal("old", "good"), self.task["allowed_paths"], "candidate")
        with Store(self.state / "state.sqlite", load_plan(self.plan)) as store:
            store.transition("T1", "IMPLEMENTING", base=self.base, worktree=str(wt), attempts=1)
            store.transition("T1", "VALIDATING", candidate=sha, revalidate=1)
            store.transition("T1", "REVIEWING")
            store.transition("T1", "VERIFIED")
        fake = FakeTeam()
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("resume")), 0)
        self.assertEqual(fake.calls, 0)

    def test_tampered_checkpoint_evidence_invalidates_report(self):
        fake = FakeTeam()
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("run")), 0)
        manifests = [json.loads(p.read_text(encoding="utf-8")) for p in self.state.glob("runs/T1/*/manifest.json")]
        good = next(m for m in manifests if m["review"])
        (self.state / "runs/T1" / good["run_id"] / "cpu/stdout.log").write_text("tamper", encoding="utf-8")
        main(self.args("report"))
        report = json.loads((self.state / "report.json").read_text(encoding="utf-8"))
        self.assertEqual(report["local_gate"], "FAIL")
        self.assertTrue(report["checkpoint_errors"])

    def test_preview_is_not_execution_authorization(self):
        plan = json.loads(self.plan.read_text(encoding="utf-8"))
        plan["authorized"] = False
        self.plan.write_text(json.dumps(plan), encoding="utf-8")
        fake = FakeTeam()
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("run")), 2)
        self.assertEqual(fake.calls, 0)

    def test_preflight_blocks_before_paid_model_call(self):
        policy = json.loads(self.policy.read_text(encoding="utf-8"))
        policy["cases"][0]["availability"] = "BLOCKED"
        self.policy.write_text(json.dumps(policy), encoding="utf-8")
        fake = FakeTeam()
        with patch("tools.agent.orchestrator.Team", return_value=fake):
            self.assertEqual(main(self.args("run")), 2)
        self.assertEqual(fake.calls, 0)

    def test_blocked_worker_cannot_launch_or_pass(self):
        case = {"id": "gpu", "timeout": 1, "availability": "BLOCKED",
                "argv": [sys.executable, "-c", "raise RuntimeError('must not run')"]}
        result = validate(case, self.repo, self.home / "blocked", self.base, digest(case))
        self.assertEqual(result["status"], "BLOCKED")
        self.assertFalse((self.home / "blocked/stdout.log").exists())

    def test_pi_is_tool_free_and_no_batch_shell(self):
        argv = command("pi")
        self.assertFalse(argv[0].lower().endswith((".cmd", ".bat")))
        self.assertTrue(set(FLAGS) <= set(argv))


if __name__ == "__main__":
    unittest.main()
