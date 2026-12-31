#!/usr/bin/env python3
"""Compile the production scheduler CPU-time regression with sanitizers."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    compiler = shutil.which("clang") or shutil.which("cc")
    if compiler is None:
        raise RuntimeError("a C compiler is required")
    temporary = Path(os.environ.get("TMPDIR", str(ROOT / "out" / "tmp")))
    temporary.mkdir(parents=True, exist_ok=True)
    environment = {**os.environ, "TMPDIR": str(temporary)}
    with tempfile.TemporaryDirectory(prefix="reliefos-cpu-accounting-",
                                     dir=temporary) as directory:
        executable = str(Path(directory) / "cpu-accounting")
        subprocess.run([
            compiler, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer", "-ffunction-sections", "-fdata-sections",
            "-Wl,--gc-sections", "-D__KERNEL__", "-Itools/tests/host-include",
            "-Iinclude", "-Iinclude/uapi", "tools/tests/host_spinlock_fixture.c",
            "tools/tests/cpu_accounting_test.c", "tools/tests/user_namespace_fixture.c",
            "kernel/sched/pid_namespace.c", "kernel/sched/rt.c", "kernel/locking/rtmutex.c",
            "lib/rbtree.c",
            "-o", executable,
        ], cwd=ROOT, env=environment, check=True)
        subprocess.run([executable], cwd=ROOT, env=environment,
                       check=True, timeout=30)


if __name__ == "__main__":
    main()
