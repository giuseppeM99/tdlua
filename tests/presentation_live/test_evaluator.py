#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Check I4 acceptance and failure paths against two sanitized worker ledgers."""
import argparse
import copy
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path
import tempfile

spec = spec_from_file_location("presentation_runner", Path(__file__).with_name("run.py"))
runner = module_from_spec(spec)
spec.loader.exec_module(runner)


def verify(directory):
    summary = json.loads((directory / "summary.json").read_text())
    backend, abi = summary["backend"], summary["lua_abi"]
    evidence = {role: json.loads((directory / f"{role}.evidence.json").read_text())
                for role in ("A", "B")}
    assert not runner.requirements(evidence, backend, abi)
    for role, name in (("A", "client"), ("B", "cleanup"), ("B", "i4-screen"),
                       ("B", "i4-retired"), ("A", "i4-replace")):
        changed = copy.deepcopy(evidence)
        del changed[role][name]
        assert runner.requirements(changed, backend, abi), name
    changes = [
        ("B", "i4-drop", 0, 2, "1"),
        ("B", "i4-screen", 3, 1, evidence["B"]["i4-screen"][0][1]),
        ("B", "i4-screen", 0, 2, "0"),
        ("A", "cleanup", 0, 4, "uncertain"),
        ("A", "i4-start-request", 0, 1, evidence["B"]["i4-screen"][0][-1]),
    ]
    for role, name, row, field, invalid in changes:
        changed = copy.deepcopy(evidence)
        changed[role][name][row][field] = invalid
        assert runner.requirements(changed, backend, abi), name
    assert runner.requirements({"A": evidence["A"]}, backend, abi)
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "worker.stdout"
        log.write_text("RTC_EVIDENCE i4-start first 1 2\nRTC_EVIDENCE i4-start invalid secret\n")
        assert runner.rows(log) == {"i4-start": [["first", "1", "2"]]}
    print(f"PASS {backend} evaluator: positive ledger, 11 rejection checks and allowlist")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, nargs="+")
    for path in parser.parse_args().directory:
        verify(path)
