#!/usr/bin/env python3
"""Build and run the task-exit logging and subreaper contract fixtures.

The fixtures compile the real scheduler exit path, covering the one-time
unlocked diagnostic and the new owner's SIGCHLD and wait after reparenting.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

INCLUDES = [
    "-D__KERNEL__", "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
]


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="reliefos-exit-log-") as directory:
        for fixture in ("task_exit_logging", "task_subreaper"):
            binary = Path(directory) / fixture
            subprocess.run(
                ["clang", "-std=c11", "-g", "-O1",
                 "-ffunction-sections", "-fdata-sections",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 *INCLUDES, "-Wl,--gc-sections",
                 f"tools/tests/{fixture}_test.c", "fs/vfs/lookup_cache.c", "fs/mnt_idmapping.c",
                 "kernel/sched/pid_namespace.c", "kernel/sched/rt.c", "kernel/locking/rtmutex.c",
                 "lib/rbtree.c", "tools/tests/user_namespace_fixture.c",
                 "tools/tests/host_spinlock_fixture.c", "-o", str(binary)],
                cwd=ROOT, check=True)
            result = subprocess.run([str(binary)], cwd=ROOT, timeout=30)
            print(f"{fixture}: " + ("PASS" if result.returncode == 0 else "FAIL"))
            if result.returncode:
                return result.returncode
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
