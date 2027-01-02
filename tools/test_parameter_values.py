#!/usr/bin/env python3
"""Check native parameter scalars, strings, short reads and transactional allocation."""
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefnt-parameter-values-") as directory:
    binary = Path(directory) / "parameters"
    subprocess.run(["clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-fno-pie", "-no-pie", "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
                    "tools/tests/parameter_values_test.c", "kernel/params/value.c",
                    "tools/tests/host_spinlock_fixture.c", "-o", str(binary)], cwd=ROOT, check=True)
    subprocess.run([str(binary)], cwd=ROOT, check=True)
