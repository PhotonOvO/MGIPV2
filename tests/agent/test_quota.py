import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, call, patch

from tools.agent.core import ContractError
from tools.agent.quota import Quota, windows


def snapshot(short, week):
    return windows({"rateLimitsByLimitId": {"codex": {
        "primary": {"windowDurationMins": 300, "usedPercent": 100 - short, "resetsAt": 1100},
        "secondary": {"windowDurationMins": 10080, "usedPercent": 100 - week, "resetsAt": 5000}
    }}})


class QuotaTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.state = Path(temporary.name)
        self.watcher = Mock()
        self.watcher.ask.return_value = {"poll_seconds": 600}
        self.quota = Quota(self.state, ["codex"], self.watcher)

    def test_both_windows_required_and_timer_cannot_authorize(self):
        with patch("tools.agent.quota.time.time", return_value=1000), patch(
                "tools.agent.quota.read_limits", side_effect=[
                    snapshot(5, 50), snapshot(100, 4), snapshot(6, 6)]), patch.object(
                self.quota, "sleep") as sleep:
            self.assertTrue(self.quota.wait("A"))
        self.assertEqual(sleep.call_args_list, [call(101), call(600)])
        self.watcher.ask.assert_called_once()
        self.assertEqual(json.loads(self.quota.status.read_text())["state"], "AVAILABLE")

    def test_invalid_windows_block(self):
        for invalid in ({}, {"rateLimits": {"primary": None}}):
            with self.assertRaises(ContractError):
                windows(invalid)
        with self.assertRaises(ContractError):
            snapshot(-1, 90)

    def test_rpc_failure_and_watcher_failure_stay_closed(self):
        self.watcher.ask.side_effect = ContractError("offline")
        with patch("tools.agent.quota.read_limits", side_effect=[
                OSError(), snapshot(0, 99), snapshot(50, 99)]), patch.object(self.quota, "sleep") as sleep:
            self.quota.wait("D")
        self.assertEqual(sleep.call_args_list, [call(300), call(300)])

    def test_manual_pause_prevents_reactivation(self):
        with patch("tools.agent.quota.read_limits", return_value=snapshot(5, 90)) as query, patch(
                "tools.agent.quota.time.sleep", side_effect=lambda seconds: (self.state / "pause.request").touch()):
            with self.assertRaisesRegex(ContractError, "Manual pause"):
                self.quota.wait("D")
        query.assert_called_once()
