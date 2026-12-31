#!/usr/bin/env python3
"""Exercise the production I2C HID transport and its ACPI binding."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory(prefix="reliefnt-i2c-touchpad-") as directory:
    for fixture in ("i2c_touchpad_test", "i2c_touchpad_acpi_test", "hid_multitouch_frames_test"):
        binary = Path(directory) / fixture
        subprocess.run([
            "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-Iinclude", "-Iinclude/uapi", f"tools/tests/{fixture}.c", "-o", str(binary),
        ], cwd=ROOT, check=True)
        subprocess.run([str(binary)], check=True, timeout=10)
