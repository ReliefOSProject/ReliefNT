#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Inject USB failures through the RTL8153 driver's real I/O callbacks."""

import os
from pathlib import Path
import subprocess
import tempfile


root = Path(__file__).resolve().parents[1]
temporary = Path(os.environ.get("TMPDIR", str(root / "out/tmp")))
temporary.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="reliefnt-rtl8153-recovery-", dir=temporary) as work:
    binary = Path(work) / "rtl8153-recovery"
    subprocess.run([
        "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
        # Unexercised driver registration tables must remain collectable.
        "-mllvm", "-asan-globals=0",
        "-Iinclude", "-Iinclude/uapi", "tools/tests/rtl8153_recovery_test.c",
        "-o", str(binary),
    ], cwd=root, check=True)
    subprocess.run([str(binary)], cwd=root, check=True, timeout=20)
