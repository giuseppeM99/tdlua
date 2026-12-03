#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Reuse C1.8 administration and the external RTMPS publisher with a TDLua viewer."""
import argparse
import hashlib
from importlib.util import module_from_spec, spec_from_file_location
import os
from pathlib import Path
import sys
import time

SUPERVISOR_SHA256 = "bbbd44c3f65668722133783332e4e32c38661ed4af9066c107c9b32cfe74a88c"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def supervisor(path):
    if digest(path) != SUPERVISOR_SHA256:
        raise ValueError("unverified C1.8 supervisor")
    spec = spec_from_file_location("c18_supervisor", path)
    service = module_from_spec(spec)
    spec.loader.exec_module(service)
    return service


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--authorized", action="store_true")
    parser.add_argument("--backend", choices=["json", "native"])
    parser.add_argument("--sha256")
    for option in ("research-runner", "module", "config", "publisher", "source", "td-json", "out", "lock"):
        parser.add_argument(f"--{option}", type=Path)
    args = parser.parse_args()
    if not args.authorized:
        print("OFFLINE PLAN I6. No account data read.")
        return
    if not all(vars(args).values()):
        parser.error("authorized I6 requires both module identity and test resources")
    module = args.module.resolve(strict=True)
    if module.name != "tdlua.so" or digest(module) != args.sha256:
        parser.error("verified tdlua.so required")
    if args.config.stat().st_mode & 0o077:
        parser.error("private configuration must have owner-only permissions")
    service = supervisor(args.research_runner.resolve(strict=True))
    launch, ingest = service.launch, service.ingest_url
    output = args.out.resolve()

    def authorize_ingest(credentials):
        url, scheme = ingest(credentials)
        if scheme != "rtmps":
            raise RuntimeError("RTMPS required for this campaign")
        return url, scheme

    def launch_after_viewer(binary, argv, data, out, stem, env=None):
        if stem == "publisher":
            end = time.monotonic() + 28
            ready = out / "viewer-awaiting"
            while not ready.exists() and time.monotonic() < end:
                time.sleep(.05)
            if not ready.exists():
                raise RuntimeError("viewer did not confirm pre-ingest state")
        return launch(binary, argv, data, out, stem, env=env)

    service.ingest_url = authorize_ingest
    service.launch = launch_after_viewer
    os.environ.update(TDLUA_I6_MODULE=str(module), TDLUA_I6_BACKEND=args.backend, TDLUA_I6_SHA=args.sha256)
    sys.argv = [str(args.research_runner), "--authorized", "--viewer", str(Path(__file__).with_name("viewer.py"))]
    for option in ("config", "publisher", "source", "td_json", "out", "lock"):
        sys.argv.extend(("--" + option.replace("_", "-"), str(getattr(args, option))))
    try:
        return service.main()
    finally:
        if output.is_dir() and digest(module) != args.sha256:
            (output / "module-integrity-failure").write_text("Module changed during trial\n")
            raise RuntimeError("module changed during trial")


if __name__ == "__main__":
    sys.exit(main())
