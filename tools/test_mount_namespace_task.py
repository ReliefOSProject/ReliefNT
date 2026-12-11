#!/usr/bin/env python3
"""Exercise mount namespace creation and switching with the real scheduler."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory(prefix="reliefnt-mount-namespace-task-") as directory:
    output = str(Path(directory) / "mount_namespace_task")
    subprocess.run([
        "cc", "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all", "-ffunction-sections", "-fdata-sections",
        "-Wl,--gc-sections", "-fno-pie", "-no-pie", "-Iinclude", "-Iinclude/uapi",
        "tools/tests/mount_namespace_task_test.c", "kernel/syscall/process/clone.c",
        "kernel/sched/pid_namespace.c",
        "kernel/syscall/process/setns.c", "kernel/device/mapping.c", "fs/security/access.c",
        "fs/vfs/lookup_cache.c", "fs/vfs/attributes.c", "fs/nsfs/namespace.c",
        "-o", output,
    ], cwd=ROOT, check=True)
    subprocess.run([output], cwd=ROOT, check=True, timeout=20)
