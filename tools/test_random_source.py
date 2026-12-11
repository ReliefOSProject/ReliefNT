#!/usr/bin/env python3
"""Run known-answer tests against the kernel RNG primitives."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefnt-random-source-") as directory:
    binary = Path(directory) / "random-source"
    subprocess.run([
        "cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-Iinclude", "tools/tests/random_source_test.c",
        "kernel/random/sha3.c", "kernel/random/chacha.c", "-o", binary,
    ], cwd=ROOT, check=True)
    subprocess.run([binary], check=True)
