#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compile the real station core separately and exercise its asynchronous lifecycle."""
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
output = Path(os.environ.get("RELIEFNT_TEST_OUT", ROOT / "out/host-tests/wlan_station")).resolve()
output.mkdir(parents=True, exist_ok=True)
binary = output / "wlan_station_test"
subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-DCONFIG_WLAN=1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-fno-pie", "-no-pie", "-Iinclude", "-Iinclude/uapi",
                "tools/tests/wlan_station_test.c", "net/wireless/station.c", "-o", str(binary)],
               cwd=ROOT, check=True)
subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=15)
