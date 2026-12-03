#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Export the object files and response file needed to relink a Linux module."""
import argparse
from pathlib import Path
import shlex
import shutil
import sys

sys.path.insert(0, str(Path(__file__).parent))
from importlib import import_module

module_link_command = import_module("relink-linux").module_link_command

PREFIXES = ("-Wl,--version-script,", "-Wl,-Map,")


def add_input(directory, source, copied):
    source = source.resolve(strict=True)
    if source not in copied:
        target = directory / "inputs" / f"{len(copied):03d}" / source.name
        target.parent.mkdir(parents=True)
        shutil.copy2(source, target)
        copied[source] = str(target.relative_to(directory))
    return copied[source]


def export_relink(build, output):
    command = module_link_command(build)
    output.mkdir()
    copied = {}
    args = [arg for arg in command[1:] if not arg.startswith(("-Wl,--dependency-file=", "-ffile-prefix-map="))]
    args[args.index("-o") + 1] = "tdlua.so"
    for i, value in enumerate(args):
        if value.startswith(PREFIXES):
            if value.startswith("-Wl,-Map,"):
                args[i] = "-Wl,-Map,tdlua.map"
            else:
                source = build / value.split(",", 2)[2]
                args[i] = "-Wl,--version-script," + add_input(output, source, copied)
            continue
        if value.startswith("-") or value == "tdlua.so":
            continue
        file = build / value
        if file.suffix == ".a" or file.suffix == ".o":
            args[i] = add_input(output, file, copied)
        elif file.is_absolute() and file.is_relative_to("/usr/lib") and ".so" in file.name:
            # Leave host system dependencies under the toolchain's lookup path.
            if file.suffix == ".so" and file.name.startswith("lib"):
                args[i] = "-l" + file.name[3:-3]
            else:
                args[i] = "-l:" + file.name
        else:
            raise ValueError(f"unrecognized link argument {value!r}")
    (output / "link.rsp").write_text("\n".join(shlex.quote(arg) for arg in args) + "\n")
    (output / "relink.sh").write_text(
        '#!/bin/sh\nset -eu\ncd "$(dirname "$0")"\nexec "${CXX:-c++}" @link.rsp\n'
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    export_relink(args.build.resolve(strict=True), args.output.resolve())


if __name__ == "__main__":
    main()
