#!/usr/bin/env python3
"""Exercise native Linux-style builtin initcall records using the kernel link order."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def run_initcall_fixture(source):
    with tempfile.TemporaryDirectory(prefix="reliefnt-initcalls-") as directory:
        work = Path(directory)
        script = work / "initcalls.ld"
        kernel_script = (ROOT / "arch/x86_64/linker.ld").read_text()
        first = "__initcall_start = .;"
        last = "KEEP(*(.exitcall.exit))"
        sections = kernel_script[kernel_script.index(first):kernel_script.index(last) + len(last)]
        script.write_text("SECTIONS { .initcalls : ALIGN(8) {\n" + sections +
                          "\n} } INSERT AFTER .data;\n")
        binary = work / "initcalls"
        subprocess.run(["clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                        "-fno-pie", "-no-pie", "-Iinclude", "-Iinclude/uapi",
                        source, "kernel/init/initcalls.c",
                        "-Wl,-T," + str(script), "-o", str(binary)], cwd=ROOT, check=True)
        subprocess.run([str(binary)], check=True, timeout=10)


class Initcalls(unittest.TestCase):
    def test_failure_propagation_and_continuation(self):
        run_initcall_fixture("tools/tests/initcalls_test.c")


if __name__ == "__main__":
    unittest.main()
