#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Check the I5 evaluator against sanitized two-account ledgers."""
import argparse
import copy
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path
import tempfile

spec = spec_from_file_location("conference_runner", Path(__file__).with_name("run.py"))
runner = module_from_spec(spec)
spec.loader.exec_module(runner)


def verify(directory):
    summary = json.loads((directory / "summary.json").read_text())
    backend, abi = summary["backend"], summary["lua_abi"]
    evidence = {role: json.loads((directory / f"{role}.evidence.json").read_text()) for role in "AB"}
    assert not runner.requirements(evidence, backend, abi)
    for role, name in (("A", "client"), ("A", "member"), ("A", "retired"), ("B", "leave"), ("B", "av")):
        changed = copy.deepcopy(evidence)
        del changed[role][name]
        assert runner.requirements(changed, backend, abi), name
    for role, name, row, field, invalid in (
        ("A", "paused", 0, 0, "0"),
        ("A", "crypto_window", 0, 3, "0"),
        ("B", "crypto_window", 1, 4, "0"),
        ("B", "crypto", 3, 11, "1"),
        ("B", "leave", 1, 5, "unverified"),
        ("B", "av", 1, 7, "0"),
        ("B", "av", 1, 7, "4"),
    ):
        changed = copy.deepcopy(evidence)
        changed[role][name][row][field] = invalid
        assert runner.requirements(changed, backend, abi), name
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "worker.stdout"
        log.write_text("RTC_EVIDENCE member initial 1 2\nRTC_EVIDENCE member invalid secret\n")
        assert runner.rows(log) == {"member": [["initial", "1", "2"]]}
    print(f"PASS {backend} evaluator: positive ledger, 12 rejection checks and allowlist")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, nargs="+")
    for path in parser.parse_args().directory:
        verify(path)
