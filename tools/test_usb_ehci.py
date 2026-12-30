#!/usr/bin/env python3
"""Exercise real EHCI descriptors/configuration and shared USB boot HID."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class USBEnhancedHost(unittest.TestCase):
    def _run_fixture(self, fixture, *sources):
        with tempfile.TemporaryDirectory(prefix="reliefnt-ehci-") as directory:
            binary = Path(directory) / fixture
            subprocess.run([
                "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all", "-Iinclude", "-Iinclude/uapi",
                f"tools/tests/{fixture}.c", *sources, "-o", str(binary),
            ], cwd=ROOT, check=True)
            subprocess.run([str(binary)], check=True, timeout=20)

    def test_dma_configuration_and_input(self):
        self._run_fixture(
            "usb_ehci_test", "drivers/usb/ehci/transfer.c", "drivers/usb/core/descriptors.c",
            "drivers/usb/ehci/clock.c", "drivers/usb/core/hid.c",
        )

    def test_hub_enumeration_retry_budget(self):
        self._run_fixture("usb_ehci_hub_test", "drivers/usb/ehci/ports.c")

    def test_powered_hub_composite_input(self):
        self._run_fixture(
            "usb_ehci_rmh_test", "tools/tests/usb_printer_xhci_stub.c",
            "drivers/usb/core/descriptors.c", "drivers/usb/core/hid.c",
            "drivers/usb/ehci/ports.c", "drivers/usb/ehci/devices.c",
            "drivers/usb/ehci/transfer.c", "drivers/usb/ehci/bandwidth.c",
            "drivers/usb/ehci/periodic.c",
        )

    def test_periodic_admission_and_tree(self):
        self._run_fixture(
            "usb_ehci_bandwidth_test", "drivers/usb/ehci/periodic.c",
            "drivers/usb/ehci/transfer.c", "drivers/usb/ehci/bandwidth.c",
        )


if __name__ == "__main__":
    unittest.main()
