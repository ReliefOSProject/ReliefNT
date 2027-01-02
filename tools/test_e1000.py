#!/usr/bin/env python3
"""Exercise e1000 through its PCI, DMA and net_device interfaces."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
temporary = Path(os.environ.get("TMPDIR", str(ROOT / "out/tmp")))
temporary.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="reliefos-e1000-", dir=temporary) as work:
    binary = Path(work) / "e1000"
    subprocess.run([
        "clang", "-std=c11", "-D__KERNEL__", "-DMODULE", '-DKBUILD_MODNAME="e1000"',
        "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-mllvm", "-asan-globals=0",
        "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
        "tools/tests/e1000_init_test.c", "tools/tests/host_spinlock_fixture.c",
        "drivers/net/ethernet/intel/e1000/e1000_main.c", "-o", str(binary),
    ], cwd=ROOT, check=True)
    subprocess.run([str(binary)], check=True, timeout=20)
