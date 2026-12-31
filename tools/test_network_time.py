#!/usr/bin/env python3
"""Execute the kernel packet/interface implementations with ASan and UBSan."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

def main():
    with tempfile.TemporaryDirectory(prefix="reliefnt-network-time-") as directory:
        for name in ("net_interface", "net_packet", "time_discipline", "timekeeper_discipline", "driver_control"):
            binary = Path(directory) / name
            sources = [f"tools/tests/{name}_test.c"]
            includes = ["-Iinclude", "-Iinclude/uapi"]
            if name == "net_packet":
                includes.insert(0, "-Itools/tests/host-include")
                includes.append("-DRELIEFNT_TEST_NO_VETH")
                sources.extend(("tools/tests/host_spinlock_fixture.c", "tools/tests/user_namespace_fixture.c",
                                "tools/tests/net_namespace_fixture.c", "net/socket/filter.c", "net/core/net_namespace.c",
                                "net/ipv6/state.c", "kernel/user_namespace.c"))
            if name == "timekeeper_discipline":
                includes.insert(0, "-Itools/tests/host-include")
                sources.extend(("tools/tests/host_spinlock_fixture.c",
                                "kernel/time/time_discipline.c", "drivers/rtc/lib.c"))
            if name == "driver_control":
                includes.append("-DCONFIG_MODULES=1")
                sources.append("kernel/syscall/system/modules.c")
            subprocess.run(["clang", "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                *includes, *sources,
                "-o", str(binary)], cwd=ROOT, check=True)
            subprocess.run([str(binary)], check=True, timeout=15)

if __name__ == "__main__":
    main()
