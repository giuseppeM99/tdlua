#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Run the I4 Lua campaign and publish only structured synthetic evidence."""
import argparse
import json
import os
from pathlib import Path
import re
import signal
import sys

# Reuse the I3 supervision and secure worker environment.
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "rtc_live"))
from run import ACKNOWLEDGEMENT, Bounds, configured_workers, digest, supervise, write_json

SCHEMAS = {
    "module": r"(json|native) (5\.2|5\.3) [0-9.\-]+ [0-9.]+",
    "runtime": r"[0-9.]+",
    "ready": r"group-first \d+ joined \d+",
    "av": r"group-(first|add|after-stop) \d+ \d+ \d+ \d+ \d+ \d+ \d+",
    "cleanup": r"group-first (true|false) (true|false) (ok|error|unknown|none|pending) (confirmed|uncertain|none|pending) (group_left_active|unverified) \d+",
    "client": r"(ok|error|unknown) (true|false) \d+",
    "i4-start-request": r"first \d+",
    "i4-start": r"(first|restart) \d+ \d+",
    "i4-screen": r"(first|added|replaced|restart) \d+ \d+ \d+ \d+",
    "i4-drop": r"\d+ \d+ \d+ \d+",
    "i4-add": r"\d+ \d+ \d+",
    "i4-replace": r"\d+ \d+",
    "i4-stop": r"\d+ \d+",
    "i4-retired": r"\d+ \d+",
    "i4-parent-stop": r"\d+ \d+",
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
    if set(workers) != {"A", "B"}:
        return ["evidence from both accounts is required"]
    errors = []

    for role, evidence in workers.items():
        def check(value, reason):
            if not value:
                errors.append(f"{role}: {reason}")
        def event(name, size):
            group = evidence.get(name, [])
            check(len(group) == size, f"{name} evidence absent or duplicated")
            return group

        module = event("module", 1)
        runtime = event("runtime", 1)
        check(module and runtime and module[0][:2] == [backend, abi] and module[0][3] == runtime[0][0],
              "module identity mismatch")
        camera = event("ready", 1)
        expected_media = (["group-first", "group-add", "group-after-stop", "group-add"] if role == "A" else
                          ["group-first", "group-add", "group-add", "group-add", "group-add", "group-after-stop", "group-add"])
        media = event("av", len(expected_media))
        check([item[0] for item in media] == expected_media, "unexpected main AV windows")
        for _, track, start, end, audio, good_audio, video, good_video in media:
            check(camera and track == camera[0][1] and int(start) >= int(camera[0][3]) and int(start) < int(end)
                  and 20 <= int(good_audio) <= int(audio) and 5 <= int(good_video) <= int(video),
                  "main AV criteria not met")
        cleanup = event("cleanup", 1)
        check(cleanup and cleanup[0][1:6] == ["true", "true", "ok", "confirmed", "group_left_active"],
              "group cleanup unconfirmed")
        client = event("client", 1)
        check(client and client[0][:2] == ["ok", "true"], "client terminal unconfirmed")
        if cleanup and client:
            check(int(client[0][-1]) >= int(cleanup[0][-1]), "client closed before group cleanup")

        if role == "A":
            request = event("i4-start-request", 1)
            starts = event("i4-start", 2)
            stop = event("i4-stop", 1)
            replaced = event("i4-replace", 1)
            last = event("i4-parent-stop", 1)
            if len(starts) == 2 and stop and last and replaced and request:
                first, restart = starts
                check(first[0] == "first" and restart[0] == "restart" and first[1] != restart[1]
                      and first[1] == replaced[0][0] == stop[0][0] and restart[1] == last[0][0]
                      and int(request[0][1]) < int(first[2]) < int(replaced[0][1]) < int(stop[0][1]) < int(restart[2]) < int(last[0][1]),
                      "local presentation incarnation or stop order")
        else:
            screens = event("i4-screen", 4)
            drop = event("i4-drop", 1)
            add = event("i4-add", 1)
            retired = event("i4-retired", 2)
            for _, track, good, total, _ in screens:
                check(camera and track != camera[0][1] and 5 <= int(good) <= int(total),
                      "presentation content or mapping unconfirmed")
            if len(screens) == 4 and len(retired) == 2 and drop and add:
                first, added, replaced, restart = screens
                check([item[0] for item in screens] == ["first", "added", "replaced", "restart"]
                      and first[1] == added[1] == replaced[1] == drop[0][0] == add[0][0] == retired[0][0]
                      and first[1] != restart[1] == retired[1][0]
                      and drop[0][2] == "0" and int(add[0][1]) > int(drop[0][1])
                      and int(first[-1]) < int(drop[0][-1]) < int(add[0][-1]) < int(added[-1])
                      < int(replaced[-1]) < int(retired[0][-1]) < int(restart[-1]) < int(retired[1][-1]),
                      "remote retirement, restart or DROP/ADD unconfirmed")
    a, b = workers["A"], workers["B"]
    starts, screens, retired = a.get("i4-start", []), b.get("i4-screen", []), b.get("i4-retired", [])
    request, replace_event = a.get("i4-start-request", []), a.get("i4-replace", [])
    if len(starts) == 2 and len(screens) == 4 and len(retired) == 2 and request and replace_event:
        if not (int(request[0][-1]) < int(screens[0][-1]) < int(replace_event[0][-1]) < int(screens[2][-1])
                < int(retired[0][-1]) < int(starts[1][-1]) < int(screens[3][-1]) < int(retired[1][-1])):
            errors.append("cross-account presentation windows do not match the start/restart timeline")
    a_av, b_av = a.get("av", []), b.get("av", [])
    stop, cleanup = a.get("i4-stop", []), a.get("cleanup", [])
    if len(a_av) == 4 and len(b_av) == 7 and len(retired) == 2 and stop and cleanup:
        if not (int(stop[0][-1]) <= int(a_av[2][2]) and int(retired[0][-1]) <= int(b_av[5][2])
                and int(a_av[-1][3]) < int(cleanup[0][-1])):
            errors.append("main AV after stop or before parent cleanup unconfirmed")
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
        print("OFFLINE PLAN I4. No credentials or workers opened.")
        return 0
    if args.confirm != ACKNOWLEDGEMENT or not all((args.module, args.sha256, args.config, args.out)):
        parser.error("I4 live requires explicit approval, module digest, private config and trial path")
    module = args.module.resolve(strict=True)
    if module.name != "tdlua.so" or digest(module) != args.sha256:
        parser.error("verified tdlua.so required")
    config = json.loads(args.config.read_text())
    accounts = config["accounts"]
    if set(accounts) != {"A", "B"} or accounts["A"]["user_id"] == accounts["B"]["user_id"]:
        parser.error("two approved accounts required")
    if len({Path(account["db"]).resolve(strict=True) for account in accounts.values()}) != 2:
        parser.error("separate database directories required")
    if type(config["chat_id"]) is not int or config["chat_id"] >= 0:
        parser.error("an approved group chat ID is required")
    os.umask(0o077)
    directory = args.out.resolve()
    directory.mkdir(mode=0o700, exist_ok=False)
    abi = "5.2" if args.backend == "json" else "5.3"
    args.family = "group"
    args.lua = f"lua{abi}"
    info = {"backend": args.backend, "lua_abi": abi, "module_sha256": args.sha256, "verdict": "RUNNING"}
    write_json(directory / "summary.json", info)
    commands = configured_workers(args, accounts, config["chat_id"], module, directory, abi)
    worker = str(Path(__file__).resolve().with_name("worker.lua"))
    for argv, _ in commands.values():
        argv[1] = worker
    stopped = False

    def stop(_signal, _frame):
        nonlocal stopped
        stopped = True

    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, stop)
    outcome, exits = supervise(commands, directory, lambda: stopped, Bounds())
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
