#!/usr/bin/env python3
"""Exercise ptrace and PID namespace behavior through the real scheduler."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    temporary = Path(os.environ.get("TMPDIR", tempfile.gettempdir()))
    temporary.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="reliefnt-ptrace-pidns-", dir=temporary) as directory:
        binary = Path(directory) / "ptrace-pidns"
        subprocess.run([
            "clang", "-std=c11", "-O1", "-g", "-ffunction-sections", "-fdata-sections",
            "-Wl,--gc-sections", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-Iinclude", "-Iinclude/uapi", "tools/tests/ptrace_pid_namespace_test.c",
            "kernel/sched/pid_namespace.c", "kernel/syscall/ptrace.c", "fs/vfs/lookup_cache.c",
            "-o", str(binary),
        ], cwd=ROOT, check=True)
        subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=30)


if __name__ == "__main__":
    main()
