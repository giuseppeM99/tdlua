#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Prepare a private trial of TDLua's public Lua RTC API."""
import argparse
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import time

from evaluate import evaluate, read_evidence

ACKNOWLEDGEMENT = "I-authorize-the-configured-Telegram-test-accounts"
CAMPAIGNS = {
    ("json", "private"): ("L1", "5.2"),
    ("native", "private"): ("L2", "5.3"),
    ("json", "group"): ("L3", "5.2"),
    ("native", "group"): ("L4", "5.3"),
}


@dataclass(frozen=True)
class Bounds:
    trial_seconds: float = 300
    cleanup_seconds: float = 40
    poll_seconds: float = .05


def supervise(commands, directory, interrupted, bounds=Bounds()):
    children = {}
    stop = "complete"
    deadline = time.monotonic() + bounds.trial_seconds
    try:
        for role, (argv, env) in commands.items():
            if interrupted():
                break
            with (directory / f"{role}.private.stdout").open("xb") as out, \
                 (directory / f"{role}.private.log").open("xb") as err:
                children[role] = subprocess.Popen(argv, env=env, stdout=out, stderr=err)
        while True:
            if interrupted():
                stop = "interrupted"
                break
            status = [child.poll() for child in children.values()]
            if any(code not in (0, None) for code in status):
                stop = "worker_failed"
                break
            if all(code == 0 for code in status):
                break
            if time.monotonic() >= deadline:
                stop = "timeout"
                break
            time.sleep(bounds.poll_seconds)
    except OSError:
        stop = "launch_error"
    finally:
        if stop != "complete":
            for child in children.values():
                if child.poll() is None:
                    child.terminate()
            close_by = time.monotonic() + bounds.cleanup_seconds
            for child in children.values():
                try:
                    child.wait(timeout=max(0, close_by - time.monotonic()))
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
    return stop, {role: child.returncode for role, child in children.items()}


def digest(path):
    with path.open("rb") as binary:
        return hashlib.file_digest(binary, "sha256").hexdigest()


def write_json(path, value):
    pending = path.with_suffix(".tmp")
    pending.write_text(json.dumps(value, indent=2) + "\n")
    pending.replace(path)


def publish(directory, metadata):
    workers = {}
    for role in ("A", "B"):
        path = directory / f"{role}.private.stdout"
        if path.exists():
            with path.open(errors="replace") as raw:
                workers[role] = read_evidence(raw)
            rows = {event + (f":{phase}" if phase else ""): value
                    for (event, phase), value in workers[role].rows.items()}
            write_json(directory / f"{role}.evidence.json", rows)
    verdict = evaluate(metadata, workers)
    write_json(directory / "summary.json", {**metadata, **verdict})
    return 0 if verdict["verdict"] == "PASS" else 1


def configured_workers(args, accounts, chat_id, module, directory, abi):
    commands = {}
    for role, account in accounts.items():
        other = accounts["B" if role == "A" else "A"]
        env = dict(os.environ, RTC_MODULE=str(module), RTC_BACKEND=args.backend, RTC_ABI=abi)
        env["TDLUA_RTC_LIVE_AUTHORIZED"] = "operator-approved"
        env.update({f"RTC_{key.upper()}": str(account[key])
                    for key in ("user_id", "db", "api_id", "api_hash", "db_key")})
        env.update(RTC_ROLE=role, RTC_FAMILY=args.family, RTC_DIR=str(directory),
                   RTC_PEER_ID=str(other["user_id"]), RTC_CHAT_ID=str(chat_id))
        commands[role] = ([args.lua, str(Path(__file__).with_name("worker.lua"))], env)
    return commands


def launch(args):
    with args.config.open() as config_file:
        config = json.load(config_file)
    accounts = config["accounts"]
    if set(accounts) != {"A", "B"} or accounts["A"]["user_id"] == accounts["B"]["user_id"]:
        raise ValueError("two different approved accounts are required")
    databases = [Path(account["db"]).resolve(strict=True) for account in accounts.values()]
    if databases[0] == databases[1] or not all(path.is_dir() for path in databases):
        raise ValueError("two different preauthorized TDLib database directories are required")
    chat_id = config.get("chat_id")
    if args.family == "group" and (type(chat_id) is not int or chat_id == 0):
        raise ValueError("Group needs the ID of the approved preexisting video chat's owning chat")
    module = args.module.resolve(strict=True)
    if module.name != "tdlua.so" or digest(module) != args.sha256:
        raise ValueError("the module must be the exact verified tdlua.so")
    campaign, abi = CAMPAIGNS[args.backend, args.family]
    os.umask(0o077)
    args.out.mkdir(mode=0o700, parents=False, exist_ok=False)
    directory = args.out.resolve()
    bounds = Bounds()
    metadata = {
        "campaign": campaign,
        "backend": args.backend,
        "family": args.family,
        "lua_abi": abi,
        "module": module.name,
        "module_sha256": args.sha256,
        "runtime": {"synthetic": True, "audio": "PCM S16LE 48 kHz mono",
                    "tones_hz": [440, 660], "video": "I420 640x360 30 fps", "luma": [48, 196],
                    "trial_seconds": bounds.trial_seconds, "cleanup_seconds": bounds.cleanup_seconds},
    }
    write_json(directory / "summary.json", {**metadata, "verdict": "RUNNING"})
    stopped = False

    def stop(_signal, _frame):
        nonlocal stopped
        stopped = True

    previous = {sig: signal.signal(sig, stop) for sig in (signal.SIGINT, signal.SIGTERM)}
    try:
        commands = configured_workers(args, accounts, chat_id, module, directory, abi)
        metadata["stop"], metadata["exit"] = supervise(commands, directory, lambda: stopped, bounds)
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)
    try:
        metadata["module_sha256_after"] = digest(module)
    except OSError:
        metadata["module_sha256_after"] = None
    return publish(directory, metadata)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--family", choices=["private", "group"], required=True)
    parser.add_argument("--backend", choices=["native", "json"], required=True)
    parser.add_argument("--lua")
    parser.add_argument("--module", type=Path)
    parser.add_argument("--sha256")
    parser.add_argument("--config", type=Path, help="private config for explicitly approved accounts")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--live", action="store_true")
    parser.add_argument("--confirm")
    args = parser.parse_args()
    campaign, abi = CAMPAIGNS[args.backend, args.family]
    if not args.live:
        print(f"OFFLINE PLAN {campaign} {args.backend} {args.family}, Lua {abi}. No config read or workers started.")
        return 0
    if (args.confirm != ACKNOWLEDGEMENT or not all([args.config, args.module, args.out]) or
            not re.fullmatch(r"[a-f0-9]{64}", args.sha256 or "")):
        parser.error("live requires operator confirmation, private config, exact module and SHA-256, and new trial directory")
    args.lua = args.lua or f"lua{abi}"
    return launch(args)


if __name__ == "__main__":
    raise SystemExit(main())
