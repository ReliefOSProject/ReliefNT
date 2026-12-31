#!/usr/bin/env python3
"""Exercise real namespace ID maps and captured proc-control authority."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefnt-user-namespace-") as directory:
    executable = str(Path(directory) / "user-namespace")
    subprocess.run([
        "cc", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-fno-pie", "-no-pie", "-Iinclude", "-Iinclude/uapi",
        "tools/tests/user_namespace_test.c", "kernel/user_namespace.c",
        "tools/tests/user_namespace_fixture.c",
        "-o", executable,
    ], cwd=ROOT, check=True)
    subprocess.run([executable], cwd=ROOT, check=True, timeout=30)
