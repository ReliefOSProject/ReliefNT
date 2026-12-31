#!/usr/bin/env python3
"""Check PS/2 LED transactions and HID keyboard/mouse event routing."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory(prefix="input-routing-") as directory:
    flags = ["clang", "-std=c11", "-D__KERNEL__", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi"]
    executables = (
        ("input", ["tools/tests/input_routing_fixture.c", "tools/tests/input_routing_test.c"]),
        ("usb-hid-input", ["tools/tests/usb_hid_input_test.c", "tools/tests/host_spinlock_fixture.c"]),
    )
    for name, sources in executables:
        executable = Path(directory) / name
        subprocess.run([*flags, *sources, "-o", str(executable)], cwd=ROOT, check=True)
        subprocess.run([str(executable)], check=True, timeout=10)
