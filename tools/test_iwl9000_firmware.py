#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Validate the actual Intel firmware parser against malformed TLVs and API 46."""
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
output = Path(os.environ.get("RELIEFNT_TEST_OUT", ROOT / "out/host-tests/iwl9000_firmware")).resolve()
output.mkdir(parents=True, exist_ok=True)
binary = output / "iwl9000_firmware_test"
subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-pie", "-no-pie",
                "-Iinclude", "-Iinclude/uapi", "tools/tests/iwl9000_firmware_test.c",
                "drivers/net/iwl9000/firmware.c", "-o", str(binary)],
               cwd=ROOT, check=True, timeout=60)
image = os.environ.get("IWL9000_FIRMWARE_TEST_IMAGE")
subprocess.run([str(binary), *([image] if image else [])], cwd=ROOT, check=True, timeout=60)
