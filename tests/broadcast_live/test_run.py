#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Offline checks for the I6 runner boundary."""
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import tempfile
from unittest.mock import patch
import unittest

spec = spec_from_file_location("broadcast_run", Path(__file__).with_name("run.py"))
runner = module_from_spec(spec)
spec.loader.exec_module(runner)


class RunnerTest(unittest.TestCase):
    def test_offline_never_opens_config(self):
        with patch.object(runner.sys, "argv", ["run.py", "--config", "/missing"]):
            self.assertIsNone(runner.main())

    def test_supervisor_failure_propagates_and_ingest_requires_tls(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            module = folder / "tdlua.so"
            module.write_bytes(b"synthetic module")
            config = folder / "config"
            config.touch(mode=0o600)
            run_args = ["run.py", "--authorized", "--backend", "json", "--module", str(module),
                        "--sha256", runner.digest(module), "--config", str(config)]
            for option in ("research-runner", "publisher", "source", "td-json", "out", "lock"):
                run_args.extend(("--" + option, work))
            service = type("Controlled", (), {})()
            service.launch = lambda *a, **k: None
            service.ingest_url = lambda credentials: ("not-used", credentials)
            def exercise():
                with self.assertRaises(RuntimeError):
                    service.ingest_url("rtmp")
                self.assertEqual(service.ingest_url("rtmps")[1], "rtmps")
                return 1
            service.main = exercise
            with patch.object(runner.sys, "argv", run_args), patch.object(runner, "supervisor", return_value=service):
                with patch.dict(runner.os.environ):
                    self.assertEqual(runner.main(), 1)


if __name__ == "__main__":
    unittest.main()
