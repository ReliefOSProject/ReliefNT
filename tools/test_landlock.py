#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise real Landlock policy, syscall validation and retained VFS ancestry."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCES = [
    "fs/vfs/mount_tree.c", "fs/vfs/lookup_cache.c", "fs/vfs/mount_table.c", "fs/vfs/path.c",
    "fs/vfs/dentry.c", "fs/vfs/file.c", "fs/vfs/open.c", "fs/vfs/attributes.c",
    "fs/vfs/mutation.c", "fs/security/access.c", "kernel/syscall/fs/create.c",
    "kernel/syscall/fs/mutation.c", "kernel/sched/user_namespace.c",
    "kernel/landlock/policy.c", "kernel/landlock/syscall.c",
]
temporary = Path(os.environ.get("TMPDIR", ROOT / "out/tmp"))
temporary.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="reliefnt-landlock-", dir=temporary) as work:
    binary = Path(work) / "landlock-test"
    subprocess.run([
        "clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-missing-field-initializers", "-Wno-misleading-indentation",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
        "-DCONFIG_SECURITY_LANDLOCK", "-Iinclude", "-Iinclude/uapi",
        "tools/tests/landlock_test.c", *SOURCES, "-o", str(binary),
    ], cwd=ROOT, check=True)
    subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=30)
