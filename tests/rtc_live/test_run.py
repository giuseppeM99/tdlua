# SPDX-License-Identifier: BSD-3-Clause
import json
from pathlib import Path
import sys
import tempfile
import time
import unittest

from evaluate import read_evidence
from run import Bounds, publish, supervise

PREFIX = "RTC_EVIDENCE "


def evidence(backend, family, role):
    abi = "5.2" if backend == "json" else "5.3"
    rows = [f"module {backend} {abi} 0.6.4 1.8.71", "runtime 1.8.71"]
    if family == "private":
        for i, t in ((1, 1000000), (2, 3000000)):
            outgoing = (role == "A") == (i == 1)
            rows.extend([f"ready private-{i} 3 {'outgoing' if outgoing else 'incoming'} {t}",
                         f"av private-{i} 3 {t+1000} {t+350000} 31 25 12 9",
                         f"cleanup private-{i} true true {'ok' if role == 'A' else 'none'} "
                         f"confirmed private_discarded {t+600000}"])
    else:
        new_track = 5 if role == "A" else 3
        rows.extend(["ready group-first 3 joined 1000000",
                     "av group-first 3 1001000 1350000 30 25 11 8",
                     "drop 3 2 1700000 2700000 0", "add 3 3 2800000",
                     "av group-add 3 2801000 3090000 31 25 12 9"])
        if role == "A":
            rows.extend(["retired 3 3600000", "ready group-rejoin 5 stayed 4600000",
                         "cleanup group-first true true ok confirmed group_left_active 6000000"])
        else:
            rows.extend(["cleanup group-first true true ok confirmed group_left_active 3400000",
                         "ready group-rejoin 3 rejoined 4500000",
                         "cleanup group-rejoin true true ok confirmed group_left_active 6000000"])
        rows.append(f"av group-rejoin {new_track} 4700000 5200000 32 25 15 11")
    rows.append("client ok true 7000000")
    return "".join(PREFIX + row + "\n" for row in rows)


class LiveRunnerTest(unittest.TestCase):
    def campaign(self, backend="json", family="private", *, transform=lambda role, data: data,
                 code=0, pause=None, interruption=False, timed_out=False, wrong_digest=False):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            workers = {}
            for role in ("A", "B"):
                data = transform(role, evidence(backend, family, role))
                script = f"import sys, time, signal\nprint({data!r}, end='', flush=True)\n"
                if pause == role:
                    script += "signal.signal(signal.SIGTERM, signal.SIG_IGN)\ntime.sleep(10)\n"
                script += f"sys.exit({code if role == 'B' else 0})\n"
                workers[role] = ([sys.executable, "-c", script], None)
            start = time.monotonic()
            stop, exits = supervise(workers, path, lambda: interruption and time.monotonic() - start > .25,
                                    Bounds(.5 if timed_out else 3, .15, .01))
            trial = {"backend": backend, "lua_abi": "5.2" if backend == "json" else "5.3",
                     "family": family, "stop": stop, "exit": exits, "module_sha256": "a",
                     "module_sha256_after": "b" if wrong_digest else "a"}
            exit_code = publish(path, trial)
            document = json.loads((path / "summary.json").read_text())
            self.assertEqual(exit_code, int(document["verdict"] != "PASS"))
            self.assertTrue((path / "A.evidence.json").exists())
            return document

    def test_L1_to_L4_complete_evidence(self):
        for backend in ("json", "native"):
            for family in ("private", "group"):
                with self.subTest(backend=backend, family=family):
                    self.assertEqual(self.campaign(backend, family)["verdict"], "PASS")

    def test_exit_zero_incomplete(self):
        result = self.campaign(transform=lambda role, data: data.replace(PREFIX + "client ok true 7000000\n", ""))
        self.assertEqual(result["exit"], {"A": 0, "B": 0})
        self.assertIn("A: missing client", result["errors"])

    def test_worker_failure_overrides_evidence(self):
        result = self.campaign(code=3)
        self.assertEqual(result["stop"], "worker_failed")
        self.assertEqual(result["exit"]["B"], 3)
        self.assertEqual(result["verdict"], "FAIL")

    def test_drained_uncertain_cleanup(self):
        result = self.campaign("native", "group", transform=lambda role, data:
                               data.replace("confirmed group_left_active", "uncertain group_left_active"))
        self.assertIn("B: group-first cleanup unconfirmed", result["errors"])

    def test_peer_discard_reply_can_race_remote_terminal(self):
        def changed(role, data, reply, observed="private_discarded"):
            if role == "A":
                return data
            return data.replace("none confirmed private_discarded", f"{reply} confirmed {observed}")
        self.assertEqual(self.campaign(transform=lambda role, data: changed(role, data, "ok"))["verdict"], "PASS")
        for reply, observed in (("pending", "private_discarded"), ("ok", "unverified")):
            result = self.campaign(transform=lambda role, data: changed(role, data, reply, observed))
            self.assertIn("B: private-2 cleanup unconfirmed", result["errors"])

    def test_client_close_reply_and_terminal_required(self):
        for row in ("client error true", "client ok false"):
            with self.subTest(row=row):
                result = self.campaign(transform=lambda role, data: data.replace("client ok true", row))
                self.assertIn("A: client close unconfirmed", result["errors"])

    def test_timeout_and_interruption_override_evidence(self):
        for parameters, stop in (({"interruption": True}, "interrupted"), ({"timed_out": True}, "timeout")):
            with self.subTest(stop=stop):
                result = self.campaign(pause="B", **parameters)
                self.assertEqual(result["stop"], stop)
                self.assertLess(result["exit"]["B"], 0)
                self.assertEqual(result["verdict"], "FAIL")

    def test_backend_and_module_identity(self):
        result = self.campaign(transform=lambda role, data: data.replace("module json", "module native"))
        self.assertIn("A: backend or ABI mismatch", result["errors"])
        self.assertIn("module changed", self.campaign(wrong_digest=True)["errors"])

    def test_group_leave_requires_TDLib_observation(self):
        result = self.campaign("json", "group", transform=lambda role, data:
                               data.replace("group_left_active", "unverified"))
        self.assertIn("B: group-first cleanup unconfirmed", result["errors"])

    def test_group_windows_and_subscription_ack(self):
        cases = {
            "add 3 3": ("add 3 2", "A: ADD lacks a later applied revision for the same track"),
            "2801000 3090000": ("2799000 3090000", "A: ADD media outside the acknowledged window"),
            "ready group-rejoin 5": ("ready group-rejoin 3", "A: rejoin lacks retirement and a fresh track"),
            "4700000 5200000": ("4550000 5200000", "group-rejoin window starts before both participants are ready"),
            "32 25 15 11": ("32 0 15 0", "A: group-rejoin invalid AV window or insufficient new samples"),
            "2700000 0": ("2700000 1", "A: DROP quiet window failed"),
        }
        for old, (new, error) in cases.items():
            with self.subTest(old=old):
                result = self.campaign("json", "group", transform=lambda role, data:
                                       data.replace(old, new) if role == "A" else data)
                self.assertIn(error, result["errors"])

    def test_schema_rejects_malformed_and_duplicate_rows(self):
        result = read_evidence([PREFIX + "\n", PREFIX + "client ok true 1\n",
                                PREFIX + "client ok true 1\n", PREFIX + "av group-first NA\n"])
        self.assertEqual(len(result.errors), 3)


if __name__ == "__main__":
    unittest.main()
