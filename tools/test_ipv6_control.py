#!/usr/bin/env python3
"""Exercise the kernel route-netlink IPv6 control plane on the host."""
from pathlib import Path
import os
import subprocess

root = Path(__file__).resolve().parents[1]
out = Path(os.environ.get("RELIEFNT_TEST_OUT", os.environ.get("IPV6_CONTROL_OUT", root / "out/ipv6/control"))).resolve()
out.mkdir(parents=True, exist_ok=True)
binary = out / "ipv6_control_test"
subprocess.run(["cc", "-std=c11", "-O1", "-g", "-Wall", "-Wextra",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-fno-pie", "-no-pie", "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
                "tools/tests/ipv6_control_test.c", "tools/tests/host_spinlock_fixture.c",
                "tools/tests/user_namespace_fixture.c", "tools/tests/net_namespace_fixture.c", "net/socket/filter.c",
                "net/core/net_namespace.c", "net/interface/nexthop.c", "net/ipv6/state.c", "kernel/user_namespace.c",
                "-o", str(binary)], cwd=root, check=True)
subprocess.run([str(binary)], cwd=root, check=True, timeout=20)
