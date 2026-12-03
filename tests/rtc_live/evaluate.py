# SPDX-License-Identifier: BSD-3-Clause
"""Validate the same allowlisted evidence for live and simulated workers."""

import re
from dataclasses import dataclass

VERSION = re.compile(r"[0-9]{1,5}(?:\.[0-9]{1,5}){2}(?:-[0-9]{1,5}(?:\.[0-9]{1,5}){2})?\Z")
PREFIX = "RTC_EVIDENCE "
LABELS = {"private-1", "private-2", "group-first", "group-add", "group-rejoin"}


def choice(*values):
    return lambda field: field if field in values else None


def number(field):
    return int(field) if re.fullmatch(r"[0-9]{1,16}", field) else None


def version(field):
    return field if VERSION.fullmatch(field) else None


label = choice(*LABELS)
boolean = choice("true", "false")
reply = choice("none", "pending", "ok", "error", "unknown")
SCHEMA = {
    "module": (choice("json", "native"), choice("5.1", "5.2", "5.3", "5.4", "5.5"), version, version),
    "runtime": (version,),
    "ready": (label, number, choice("incoming", "outgoing", "joined", "stayed", "rejoined"), number),
    "av": (label, number, number, number, number, number, number, number),
    "drop": (number, number, number, number, number),
    "add": (number, number, number),
    "retired": (number, number),
    "cleanup": (label, boolean, boolean, reply, choice("none", "pending", "confirmed", "uncertain"),
                choice("unverified", "private_discarded", "group_left_active"), number),
    "client": (reply, boolean, number),
}
LABELED = {"ready", "av", "cleanup"}


@dataclass
class Evidence:
    rows: dict
    errors: list


def read_evidence(lines):
    rows, errors = {}, []
    for line in lines:
        if not line.startswith(PREFIX):
            continue
        if len(line) > 400:
            errors.append("oversized evidence row")
            continue
        parts = line[len(PREFIX):].split()
        if not parts:
            errors.append("empty evidence row")
            continue
        name, *values = parts
        schema = SCHEMA.get(name)
        if schema is None or len(values) != len(schema):
            errors.append("malformed evidence row")
            continue
        fields = tuple(parse(value) for parse, value in zip(schema, values))
        if any(value is None for value in fields):
            errors.append(f"invalid {name} row")
            continue
        key = (name, fields[0] if name in LABELED else "")
        if key in rows:
            errors.append(f"duplicate {name} row")
            continue
        rows[key] = fields
    return Evidence(rows, errors)


def evaluate(trial, workers):
    errors = []
    if trial["stop"] != "complete":
        errors.append(trial["stop"])
    if trial["module_sha256"] != trial["module_sha256_after"]:
        errors.append("module changed")
    for role in ("A", "B"):
        if trial["exit"].get(role) != 0:
            errors.append(f"{role}: worker failed or missing")
        evidence = workers.get(role)
        if evidence is None:
            continue
        errors += [f"{role}: {message}" for message in evidence.errors]
        validate_worker(evidence.rows, trial["family"], role, trial["backend"], trial["lua_abi"],
                        lambda message: errors.append(f"{role}: {message}"))
    if set(workers) == {"A", "B"}:
        validate_pair(trial["family"], workers, errors)
    else:
        errors.append("missing worker evidence")
    return {"verdict": "PASS" if not errors else "FAIL", "errors": errors}


def validate_worker(rows, family, role, backend, abi, fail):
    def get(event, phase=""):
        item = rows.get((event, phase))
        if item is None:
            fail(f"missing {event} {phase}".strip())
        return item

    module, runtime, client = get("module"), get("runtime"), get("client")
    if module and module[:2] != (backend, abi):
        fail("backend or ABI mismatch")
    if module and runtime and module[3] != runtime[0]:
        fail("loaded TDLib version mismatch")
    if client and client[:2] != ("ok", "true"):
        fail("client close unconfirmed")

    phases = ("private-1", "private-2") if family == "private" else ("group-first", "group-rejoin")
    ready = {phase: get("ready", phase) for phase in phases}
    av = {phase: get("av", phase) for phase in phases}
    for i, phase in enumerate(phases):
        expected = ("outgoing" if (role == "A") == (i == 0) else "incoming") if family == "private" else (
            "joined" if i == 0 else "stayed" if role == "A" else "rejoined")
        r, sample = ready[phase], av[phase]
        if r and (r[1] == 0 or r[2] != expected):
            fail(f"{phase} ready identity or direction")
        if r and sample and (sample[1] != r[1] or sample[2] < r[3]):
            fail(f"{phase} window starts before readiness or uses a different track")

    cleanup_phases = phases if family == "private" or role == "B" else phases[:1]
    cleanup = {phase: get("cleanup", phase) for phase in cleanup_phases}
    for phase, row in cleanup.items():
        sample = av["group-rejoin"] if family == "group" and role == "A" else av[phase]
        replies = {"ok"} if family == "group" or role == "A" else {"ok", "none"}
        observed = "private_discarded" if family == "private" else "group_left_active"
        if row and (row[1:3] != ("true", "true") or row[3] not in replies or
                    row[4:6] != ("confirmed", observed)):
            fail(f"{phase} cleanup unconfirmed")
        if row and (sample and row[6] < sample[3] or client and client[2] < row[6]):
            fail(f"{phase} cleanup outside lifecycle")

    if family == "private":
        previous, next_ready = cleanup["private-1"], ready["private-2"]
        if previous and next_ready and next_ready[3] < previous[6]:
            fail("second private call ready before first cleanup")
    else:
        first, rejoin = phases
        drop, add, av["group-add"] = get("drop"), get("add"), get("av", "group-add")
        if drop:
            track, revision, start, end, delivered = drop
            if revision == 0 or end - start < 1000000 or delivered != 0:
                fail("DROP quiet window failed")
            if av[first] and (track != av[first][1] or start < av[first][3]):
                fail("DROP wrong track or order")
        if drop and add and (add[0] != drop[0] or add[1] <= drop[1] or add[2] < drop[3]):
            fail("ADD lacks a later applied revision for the same track")
        add_sample = av["group-add"]
        if add and add_sample and (add_sample[1] != add[0] or add_sample[2] < add[2]):
            fail("ADD media outside the acknowledged window")
        if role == "A":
            retired = get("retired")
            if retired and (ready[first] and retired[0] != ready[first][1] or
                            ready[rejoin] and (retired[0] == ready[rejoin][1] or retired[1] > ready[rejoin][3]) or
                            add_sample and retired[1] < add_sample[3]):
                fail("rejoin lacks retirement and a fresh track")
        else:
            left = cleanup[first]
            if left and (ready[rejoin] and left[6] > ready[rejoin][3] or
                         add_sample and left[6] < add_sample[3]):
                fail("rejoin starts before B left")

    for phase, row in av.items():
        if row:
            _, track, start, end, audio, good_audio, video, good_video = row
            if track == 0 or not 0 < end-start <= 26000000 or not 20 <= good_audio <= audio or not 5 <= good_video <= video:
                fail(f"{phase} invalid AV window or insufficient new samples")


def validate_pair(family, workers, errors):
    # The workers share the host monotonic clock. Cross-check the barrier with
    # their own timestamps, including the peer that stayed connected.
    phases = ("private-1", "private-2") if family == "private" else ("group-first", "group-rejoin")
    for phase in phases:
        ready = [worker.rows.get(("ready", phase)) for worker in workers.values()]
        av = [worker.rows.get(("av", phase)) for worker in workers.values()]
        if all(ready) and all(av) and min(item[2] for item in av) < max(item[3] for item in ready):
            errors.append(f"{phase} window starts before both participants are ready")
    if family == "group":
        retired = workers["A"].rows.get(("retired", ""))
        rejoined = workers["B"].rows.get(("ready", "group-rejoin"))
        if retired and rejoined and retired[1] > rejoined[3]:
            errors.append("B rejoined before A observed retirement")
