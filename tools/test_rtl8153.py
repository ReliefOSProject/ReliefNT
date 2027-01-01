#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the actual RTL8153 register and aggregate code with a USB fixture."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
temporary = Path(os.environ.get("TMPDIR", str(root / "out/tmp")))
temporary.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="reliefnt-rtl8153-", dir=temporary) as work:
    binary = Path(work) / "rtl8153"
    subprocess.run(["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                    # Keep the unused USB and network registration tables eligible for GC.
                    "-mllvm", "-asan-globals=0",
                    "-Iinclude", "-Iinclude/uapi", "tools/tests/rtl8153_test.c",
                    "-o", str(binary)], cwd=root, check=True)
    subprocess.run([str(binary)], cwd=root, check=True, timeout=20)
