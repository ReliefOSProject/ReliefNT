#!/usr/bin/env python3
"""Exercise production ACPI discovery, HID-over-I2C transport and touch reports."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory(prefix="reliefnt-i2c-touchpad-") as directory:
    binary = Path(directory) / "touchpad"
    subprocess.run([
        "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-Iinclude", "-Iinclude/uapi", "tools/tests/i2c_touchpad_test.c",
        "drivers/input/touchpad/hid_i2c.c", "drivers/input/touchpad/report.c",
        "-o", str(binary),
    ], cwd=ROOT, check=True)
    subprocess.run([str(binary)], check=True, timeout=10)

    acpi_binary = Path(directory) / "touchpad-acpi"
    subprocess.run([
        "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-Iinclude", "-Iinclude/uapi", "-Idrivers/acpi/uacpi/include",
        "tools/tests/i2c_touchpad_acpi_test.c", "drivers/input/touchpad/acpi.c",
        "-o", str(acpi_binary),
    ], cwd=ROOT, check=True)
    for case in (
        "DELL086F", "DELL0870", "DELL0885", "DELL0886", "ACPI0C50",
        "hid-only", "gpio", "next-candidate", "inactive", "no-device",
        "blocked-device", "cleanup-failure", "enumeration-error",
    ):
        subprocess.run([str(acpi_binary), case], check=True, timeout=10)
