#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check production AC 9462 PCI admission and partial teardown with sanitizers."""
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
output = Path(os.environ.get("RELIEFNT_TEST_OUT", ROOT / "out/host-tests/iwl9000_platform")).resolve()
output.mkdir(parents=True, exist_ok=True)
binary = output / "iwl9000_platform_test"
# Check both product profiles. Large aggregate assignments can materialize
# stack temporaries even when the object itself lives in retained heap storage.
driver_sources = (
    "main", "platform", "netdev", "firmware", "transport", "rings", "upload", "command",
    "tx", "nvm", "paging", "calibration", "regulatory", "receive", "data", "key",
    "security", "scan", "context", "mlme", "station", "radio", "auth",
    "cmac", "pmf", "bearssl_aes_ct", "bearssl_aes_ct_enc", "bearssl_aes_ct_cbcenc",
)
sources = [f"drivers/net/iwl9000/{name}.c" for name in driver_sources]
sources += ["net/socket/nl80211.c", "net/socket/nl80211_key.c", "net/socket/nl80211_auth.c",
            "net/wireless/station.c"]
for optimization in ("-O0", "-O3"):
    for source in sources:
        subprocess.run([
            "clang", "--target=x86_64-unknown-none", "-std=c11", optimization,
            "-ffreestanding", "-fno-stack-protector", "-mno-red-zone", "-mgeneral-regs-only",
            "-fno-pie", "-fno-pic", "-mcmodel=large", "-Wall", "-Wextra", "-Werror",
            "-Wframe-larger-than=2048", "-Iscripts/module-include", "-Iinclude", "-Iinclude/uapi",
            "-DCONFIG_WLAN", "-c", source,
            "-o", str(output / (source.replace("/", "_") + optimization + ".o")),
        ], cwd=ROOT, check=True, timeout=60)
subprocess.run([
    "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-pie", "-no-pie",
    "-Iinclude", "-Iinclude/uapi", "-DCONFIG_WLAN", "tools/tests/iwl9000_platform_test.c",
    "drivers/net/iwl9000/platform.c", "drivers/net/iwl9000/netdev.c", "-o", str(binary),
], cwd=ROOT, check=True, timeout=60)
subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=60)
