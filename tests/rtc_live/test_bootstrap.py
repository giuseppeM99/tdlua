# SPDX-License-Identifier: BSD-3-Clause
"""Exercise the Lua worker startup before passing any TDLib parameters."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    backend, executable, module = sys.argv[1:]
    abi = {"json": "5.2", "native": "5.3"}[backend]
    worker = Path(__file__).with_name("worker.lua")
    with tempfile.TemporaryDirectory() as directory:
        # Deliberately omit RTC_DB and the API credentials. The worker must
        # refuse setup and close the local preauthorization client.
        env = {key: value for key, value in os.environ.items() if not key.startswith("RTC_")}
        env.update(TDLUA_RTC_LIVE_AUTHORIZED="operator-approved", RTC_BACKEND=backend,
                   RTC_ABI=abi, RTC_MODULE=str(Path(module).resolve()), RTC_ROLE="A",
                   RTC_PEER_ID="123", RTC_USER_ID="456", RTC_FAMILY="private",
                   RTC_DIR=directory)
        run = subprocess.run([executable, str(worker)], env=env, cwd=directory,
                             capture_output=True, text=True, timeout=20)
        assert not list(Path(directory).iterdir()), "unexpected files before authorization"
        if "bad argument #2 to 'tonumber'" in run.stderr:
            sys.exit("FAIL startup: the setting helper returned a second argument to tonumber")
        assert run.returncode == 1, (run.returncode, run.stdout, run.stderr)
        assert any(line.startswith(f"RTC_EVIDENCE module {backend} {abi} ")
                   for line in run.stdout.splitlines()), run.stdout
        assert "missing live configuration" in run.stderr, run.stderr
        assert any(line.startswith("RTC_EVIDENCE client ok true ")
                   for line in run.stdout.splitlines()), run.stdout
        assert "RTC_EVIDENCE runtime " not in run.stdout, run.stdout
    print(f"PASS {backend} Lua {abi}: bootstrap reaches missing DB guard and closes the local client")


if __name__ == "__main__":
    main()
