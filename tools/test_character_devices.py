#!/usr/bin/env python3
"""Exercise real character registration, per-open callbacks and module unload pins."""
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefnt-character-devices-") as directory:
    work = Path(directory)
    binary = work / "devices"
    initcalls = work / "initcalls.ld"
    initcalls.write_text(
        "SECTIONS { chrdev_initcalls : { test_chrdev_init = .; KEEP(*(.initcall1.init)) } } "
        "INSERT AFTER .data;\n"
    )
    subprocess.run([
        "clang", "-std=c11", "-D__KERNEL__", "-O1", "-g", "-gdwarf-4", "-Wall", "-Wextra", "-Werror",
        "-DCONFIG_MODULES=1", "-DCONFIG_MODULE_UNLOAD=1", "-ffunction-sections", "-fdata-sections",
        "-Wl,--gc-sections", "-Wl,-T," + str(initcalls), "-fno-pie", "-no-pie",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
        "tools/tests/character_devices_test.c", "tools/tests/host_spinlock_fixture.c",
        "fs/char_dev.c", "drivers/base/map.c", "lib/kobject.c", "lib/iov_iter.c",
        "kernel/syscall/fd/file.c", "kernel/sync/waitqueue.c", "kernel/module/lifecycle.c",
        "kernel/module/layout.c", "kernel/module/symbols.c", "kernel/params/value.c", "-o", binary,
    ], cwd=ROOT, check=True)
    subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=20)
