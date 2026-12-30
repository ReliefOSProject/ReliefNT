#!/usr/bin/env python3
"""Exercise the production ramoops parser and reader on simulated retained RAM."""
from pathlib import Path
import subprocess
import tempfile


root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefnt-pstore-") as directory:
    binary = Path(directory) / "pstore"
    subprocess.run([
        "cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-DCONFIG_PSTORE", "-Iinclude", "-Iinclude/uapi",
        "tools/tests/pstore_test.c", "fs/pstore/ramoops.c", "-o", str(binary),
    ], cwd=root, check=True)
    subprocess.run([str(binary)], cwd=root, check=True, timeout=15)
