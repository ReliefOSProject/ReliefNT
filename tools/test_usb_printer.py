#!/usr/bin/env python3
"""Exercise the USB Printer Class driver against a scripted host controller."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class USBPrinter(unittest.TestCase):
    def test_writes_discovery_and_disconnect(self):
        with tempfile.TemporaryDirectory(prefix="reliefnt-usb-printer-") as directory:
            binary = Path(directory) / "printer"
            command = [os.environ.get("CC", "clang"), "-std=gnu11", "-O1", "-g",
                       "-Wall", "-Wextra", "-Werror", "-pthread", "-fno-pie", "-no-pie",
                       "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                       "-Iinclude", "-Iinclude/uapi", "tools/tests/usb_printer_test.c",
                       "drivers/usb/printer/usblp.c", "fs/devfs/identity.c", "-o", str(binary)]
            build = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True,
                                 timeout=20)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("USB printer class write, discovery and disconnect tests passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
