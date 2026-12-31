#!/usr/bin/env python3
"""Exercise the real kernel PTY implementation with native Linux encodings."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefnt-linux_pty-") as directory:
    binary = Path(directory) / "linux-pty-test"
    subprocess.run([
        "clang", "-std=c11", "-g", "-O1", "-ffunction-sections", "-fdata-sections",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-D__KERNEL__", "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi", "-Wl,--gc-sections",
        "tools/tests/linux_pty_test.c", "tools/tests/host_spinlock_fixture.c",
        "drivers/tty/n_tty.c", "lib/iov_iter.c", "-o", str(binary),
    ], cwd=ROOT, check=True)
    subprocess.run([str(binary)], check=True)
