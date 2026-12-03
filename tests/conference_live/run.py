#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Run the two-account I5 Lua campaign; publish only allowlisted evidence."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import signal
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "rtc_live"))
from run import ACKNOWLEDGEMENT, Bounds, configured_workers, digest, supervise, write_json

SCHEMAS = {
    "module": r"(json|native) (5\.2|5\.3) [0-9.\-]+ [0-9.]+",
    "runtime": r"[0-9.]+",
    "member": r"(initial|rejoin) \d+ \d+",
    "av": r"(initial|rejoin)( \d+){9}",
    "paused": r"\d+ \d+ \d+",
    "retired": r"\d+ \d+",
    "crypto_window": r"(initial|rejoin)( \d+){8}",
    "crypto": r"(initial|rejoin|final|abort) (true|false)( \d+){22}",
    "leave": r"(initial|final|abort) (true|false) (true|false) (ok|error|unknown|none|pending) (confirmed|uncertain|none|pending) (left|unverified) (true|false) \d+",
    "client": r"(ok|error|unknown) (true|false) \d+",
}


def rows(path):
    events = {}
    if not path.exists():
        return events
    with path.open(errors="replace") as stream:
        for line in stream:
            if not line.startswith("RTC_EVIDENCE "):
                continue
            name, _, data = line.strip()[13:].partition(" ")
            if name in SCHEMAS and re.fullmatch(SCHEMAS[name], data):
                events.setdefault(name, []).append(data.split())
    return events


def requirements(workers, backend, abi):
    errors = []

    for role, records in workers.items():
        def check(value, reason):
            if not value:
                errors.append(f"{role}: {reason}")
        def event(name, size):
            group = records.get(name, [])
            check(len(group) == size, f"{name} evidence absent or duplicated")
            return group

        module = event("module", 1)
        runtime = event("runtime", 1)
        check(module and runtime and module[0][:2] == [backend, abi] and module[0][3] == runtime[0][0],
              "module identity mismatch")
        windows = event("av", 2)
        members = event("member", 2)
        for label, track, start, end, audio, good_audio, video, good_video, _, _ in windows:
            check(any(x[:2] == [label, track] and int(x[2]) <= int(start) for x in members)
                  and int(end) - int(start) >= 3000000
                  and 60 <= int(good_audio) <= int(audio) and 25 <= int(good_video) <= int(video),
                  "authenticated recognizable AV window missing")
        crypto_windows = event("crypto_window", 2)
        for label, start, end, encrypt, decrypt, *_ in crypto_windows:
            check(any(x[0] == label and x[2:4] == [start, end] for x in windows)
                  and int(encrypt) > 0 and int(decrypt) > 0, "crypto RX/TX missing in AV window")
        check([row[0] for row in crypto_windows] == ["initial", "rejoin"], "crypto window chronology")
        check([row[0] for row in windows] == ["initial", "rejoin"], "window chronology")
        if len(windows) == 2:
            check(int(windows[0][3]) < int(windows[1][2]), "overlapping AV windows")
        crypto = event("crypto", 3 if role == "A" else 4)
        for item in crypto:
            label, ready, members, updates, encrypted, decrypted, *_ = item
            pending, pending_bytes = map(int, item[11:13])
            if ready == "true":
                check(label in ("initial", "rejoin") and int(members) >= 2 and int(updates) > 0
                      and int(encrypted) > 0 and int(decrypted) > 0, "crypto RX/TX unproven")
            else:
                check(not pending and not pending_bytes, "crypto credits remain after leave")
        expected_crypto = (
            [("initial", "true"), ("rejoin", "true"), ("final", "false")] if role == "A" else
            [("initial", "true"), ("initial", "false"), ("rejoin", "true"), ("final", "false")])
        check([tuple(item[:2]) for item in crypto] == expected_crypto, "incomplete crypto lifecycle")
        leaves = event("leave", 1 if role == "A" else 2)
        final = event("client", 1)
        check(leaves and all(x[1:6] == ["true", "true", "ok", "confirmed", "left"] for x in leaves),
              "conference leave, engine stop or drain unconfirmed")
        check(final and final[0][:2] == ["ok", "true"] and
              all(int(leave[-1]) <= int(final[0][-1]) for leave in leaves), "client close unconfirmed")
        if role == "A":
            retired = event("retired", 1)
            paused = event("paused", 1)
            check(paused and int(paused[0][0]) >= 1900000 and int(paused[0][2]) > int(paused[0][1]),
                  "bridge did not progress without Lua")
            check(retired and len(windows) == 2 and retired[0][0] == windows[0][1]
                  and retired[0][0] != windows[1][1]
                  and int(windows[0][3]) < int(retired[0][1]) < int(windows[1][2]), "old camera not retired")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", choices=["json", "native"], required=True)
    parser.add_argument("--module", type=Path)
    parser.add_argument("--sha256")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--live", action="store_true")
    parser.add_argument("--confirm")
    args = parser.parse_args()
    if not args.live:
        print("OFFLINE PLAN I5. No credentials or workers opened.")
        return 0
    if args.confirm != ACKNOWLEDGEMENT or not all((args.module, args.sha256, args.config, args.out)):
        parser.error("I5 live requires explicit approval, module digest, private config and trial path")
    module = args.module.resolve(strict=True)
    if module.name != "tdlua.so" or digest(module) != args.sha256:
        parser.error("verified tdlua.so required")
    if args.config.stat().st_mode & 0o077:
        parser.error("private configuration must have owner-only access")
    accounts = json.loads(args.config.read_text())["accounts"]
    if set(accounts) != {"A", "B"} or accounts["A"]["user_id"] == accounts["B"]["user_id"]:
        parser.error("two approved accounts required")
    databases = {Path(account["db"]).resolve(strict=True) for account in accounts.values()}
    if len(databases) != 2:
        parser.error("separate database directories required")
    locks = [os.open(database, os.O_RDONLY | os.O_DIRECTORY) for database in sorted(databases)]
    for lock in locks:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    os.umask(0o077)
    directory = args.out.resolve()
    directory.mkdir(mode=0o700, exist_ok=False)
    abi = "5.2" if args.backend == "json" else "5.3"
    args.family = "conference"
    args.lua = f"lua{abi}"
    info = {"backend": args.backend, "lua_abi": abi, "module_sha256": args.sha256, "verdict": "RUNNING"}
    write_json(directory / "summary.json", info)
    commands = configured_workers(args, accounts, 0, module, directory, abi)
    for argv, _ in commands.values():
        argv[1] = str(Path(__file__).resolve().with_name("worker.lua"))
    stopped = False

    def stop(_signal, _frame):
        nonlocal stopped
        stopped = True

    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, stop)
    try:
        outcome, exits = supervise(commands, directory, lambda: stopped, Bounds())
    finally:
        for file in ("invite.private", "invite.private.tmp"):
            (directory / file).unlink(missing_ok=True)
        for lock in locks:
            os.close(lock)
    info.update(stop=outcome, exit=exits, module_sha256_after=digest(module))
    workers = {role: rows(directory / f"{role}.private.stdout") for role in ("A", "B")}
    for role, evidence in workers.items():
        write_json(directory / f"{role}.evidence.json", evidence)
    errors = requirements(workers, args.backend, abi)
    if outcome != "complete" or exits != {"A": 0, "B": 0}:
        errors.append("worker failure or interruption")
    if info["module_sha256_after"] != args.sha256:
        errors.append("module changed")
    info.update(verdict="FAIL" if errors else "PASS", errors=errors)
    write_json(directory / "summary.json", info)
    return int(bool(errors))


if __name__ == "__main__":
    sys.exit(main())
