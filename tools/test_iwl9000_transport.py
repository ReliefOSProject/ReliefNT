#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise Intel 9000 production DMA/upload code with an ordered PCI fixture."""
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
output = Path(os.environ.get("RELIEFNT_TEST_OUT", ROOT / "out/host-tests/iwl9000_transport")).resolve()
output.mkdir(parents=True, exist_ok=True)
binary = output / "iwl9000_transport_test"
subprocess.run([
    "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-pie", "-no-pie",
    "-Iinclude", "-Iinclude/uapi", "tools/tests/iwl9000_transport_test.c",
    "drivers/net/iwl9000/firmware.c", "drivers/net/iwl9000/transport.c",
    "drivers/net/iwl9000/rings.c", "drivers/net/iwl9000/upload.c",
    "drivers/net/iwl9000/command.c", "drivers/net/iwl9000/tx.c", "drivers/net/iwl9000/nvm.c",
    "drivers/net/iwl9000/paging.c", "drivers/net/iwl9000/calibration.c",
    "drivers/net/iwl9000/regulatory.c", "drivers/net/iwl9000/receive.c",
    "drivers/net/iwl9000/data.c", "drivers/net/iwl9000/key.c", "drivers/net/iwl9000/security.c",
    "drivers/net/iwl9000/cmac.c", "drivers/net/iwl9000/pmf.c", "drivers/net/iwl9000/auth.c",
    "drivers/net/iwl9000/bearssl_aes_ct.c", "drivers/net/iwl9000/bearssl_aes_ct_enc.c",
    "drivers/net/iwl9000/bearssl_aes_ct_cbcenc.c",
    "drivers/net/iwl9000/scan.c", "drivers/net/iwl9000/context.c", "drivers/net/iwl9000/mlme.c",
    "drivers/net/iwl9000/station.c", "drivers/net/iwl9000/radio.c", "-o", str(binary),
], cwd=ROOT, check=True, timeout=60)
subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=120,
               env={**os.environ, "ASAN_OPTIONS": "quarantine_size_mb=8:detect_leaks=1"})
