#!/usr/bin/env python3
"""Exercise the real syscall transfer engine with controlled backend completion."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="regular-file-io-") as directory:
    binary = Path(directory) / "test"
    subprocess.run(["clang", "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-Iinclude", "-Iinclude", "-Iinclude/uapi",
                    "-Iinclude", "tools/tests/regular_file_io_test.c", "tools/tests/task8_host_stubs/writable_alias_model.c", "tools/tests/task8_host_stubs/device_page_unreached.c", "fs/vfs/mount_tree.c", "fs/vfs/lookup_cache.c", "fs/vfs/file.c", "fs/vfs/open.c", "fs/vfs/attributes.c",
                    "kernel/sched/user_namespace.c", "-o", str(binary)], cwd=ROOT, check=True)
    subprocess.run([str(binary)], check=True, timeout=20)
