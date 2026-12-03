# SPDX-License-Identifier: BSD-3-Clause
import errno
import fcntl
import os
import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def wait_ready(child):
    if not select.select([child.stdout], [], [], 4)[0] or child.stdout.readline().strip() != "ready":
        raise RuntimeError("Lua session did not reach readiness")


def open_writer(path):
    until = time.monotonic() + 3
    while True:
        try:
            return os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        except OSError as error:
            if error.errno != errno.ENXIO or time.monotonic() >= until:
                raise
            time.sleep(0.01)


def receive(descriptor, size):
    collected = bytearray()
    until = time.monotonic() + 4
    while len(collected) < size and time.monotonic() < until:
        try:
            data = os.read(descriptor, min(700, size - len(collected)))
        except BlockingIOError:
            data = b""
        if data:
            collected.extend(data)
        else:
            time.sleep(0.005)
    return bytes(collected)


def check(interpreter, module, scenario, root):
    fifo = root / scenario
    os.mkfifo(fifo, 0o600)
    file = root / (scenario + ".raw")
    video = bytes(range(256)) * 96
    audio = bytes(range(120)) * 32
    if scenario != "input":
        file.write_bytes(video * 12)
    peer = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK) if scenario == "output" else None
    if peer is not None:
        fcntl.fcntl(peer, fcntl.F_SETPIPE_SZ, 4096)
    child = subprocess.Popen(
        [interpreter, str(Path(__file__).with_suffix(".lua")), module, scenario, str(fifo), str(file)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_ready(child)
        if scenario == "input":
            peer = open_writer(fifo)
            for position in range(0, len(audio), 160):
                assert os.write(peer, audio[position:position + 160]) == 160
                time.sleep(0.014)
        if scenario == "output":
            assert receive(peer, len(video) * 2) == video * 2
        if peer is not None:
            os.close(peer)
            peer = None
        stdout, stderr = child.communicate(timeout=9)
        assert child.returncode == 0, stdout + stderr
        if scenario == "input":
            assert file.read_bytes() == audio
        print(stdout.strip())
    finally:
        if peer is not None:
            os.close(peer)
        if child.poll() is None:
            child.kill()
            child.communicate()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temporary:
        for case in ("input", "output", "no_peer"):
            check(sys.argv[1], sys.argv[2], case, Path(temporary))
