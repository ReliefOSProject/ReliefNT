#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise actual nl80211 scan dumps with socket, route and allocation regressions."""
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
output = Path(os.environ.get("RELIEFNT_TEST_OUT", ROOT / "out/host-tests/nl80211_control")).resolve()
output.mkdir(parents=True, exist_ok=True)
binary = output / "nl80211_control_test"
subprocess.run(["cc", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-DCONFIG_WLAN=1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-fno-pie", "-no-pie", "-Iinclude", "-Iinclude/uapi",
                "tools/tests/ipv6_control_test.c", "net/socket/nl80211.c", "net/socket/nl80211_key.c",
                "net/socket/nl80211_auth.c",
                "net/wireless/station.c",
                "net/socket/filter.c", "net/namespace/namespace.c", "net/interface/nexthop.c",
                "net/ipv6/state.c", "kernel/sched/user_namespace.c", "-o", str(binary)],
               cwd=ROOT, check=True)
subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=20)
