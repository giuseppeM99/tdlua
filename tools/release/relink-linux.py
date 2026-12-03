#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Relink tdlua.so using the inputs of a production Ninja build."""
import argparse
from pathlib import Path
import shlex
import subprocess


def module_link_command(build):
    commands = subprocess.check_output(
        ["ninja", "-C", str(build), "-t", "commands", "tdlua"], text=True
    )
    for line in reversed(commands.splitlines()):
        args = shlex.split(line)
        if args[:2] == [":", "&&"]:
            args = args[2:]
        if args[-2:] == ["&&", ":"]:
            args = args[:-2]
        if "-shared" in args and "-o" in args and args[args.index("-o") + 1] == "tdlua.so":
            return args
    raise ValueError("could not identify the module link command")


def relink(build, output, old_name, replacement):
    args = module_link_command(build)
    matches = [
        index for index, value in enumerate(args)
        if not value.startswith("-") and Path(value).name == old_name
    ]
    if len(matches) != 1:
        raise ValueError(f"{old_name} occurs {len(matches)} times in the link inputs")
    args[matches[0]] = str(replacement)
    args[args.index("-o") + 1] = str(output)
    args = [f"-Wl,-Map,{output}.map" if arg.startswith("-Wl,-Map,") else arg for arg in args]
    subprocess.run(args, cwd=build, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("archive_name")
    parser.add_argument("replacement", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists():
        parser.error("output already exists")
    relink(args.build.resolve(), output, args.archive_name, args.replacement.resolve(strict=True))


if __name__ == "__main__":
    main()
