#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the production firmware loader with bounded files and decode faults."""
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
output = Path(os.environ.get("RELIEFNT_TEST_OUT", ROOT / "out/host-tests/firmware_loader")).resolve()
output.mkdir(parents=True, exist_ok=True)
payload = bytes(range(256)) * 32
source = output / "payload"
source.write_bytes(payload)
frames = []
for name, options in (("known", []), ("unknown", ["--no-content-size"])):
    frame = output / (name + ".zst")
    with frame.open("wb") as stream:
        subprocess.run(["zstd", "-q", "--check", *options, "-c", str(source)],
                       cwd=ROOT, check=True, stdout=stream, timeout=15)
    frames.append(frame)
binary = output / "firmware_loader_test"
subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-pie", "-no-pie",
                "-Iinclude", "-Iinclude/uapi", "tools/tests/firmware_loader_test.c",
                "kernel/device/firmware.c", "lib/decompress/zstd/zstddeclib.c", "-o", str(binary)],
               cwd=ROOT, check=True, timeout=120)
subprocess.run([str(binary), str(source), *map(str, frames)], cwd=ROOT, check=True, timeout=30)
