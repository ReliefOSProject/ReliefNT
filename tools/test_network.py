#!/usr/bin/env python3
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefos-inet-") as work:
    for name in ("udp_socket", "tcp_state"):
        binary = Path(work) / name
        subprocess.run(["cc", "-std=c11", "-O1", "-g", "-DRELIEFNT_HOST_TEST",
                        "-fsanitize=address,undefined",
                        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                        "-Iinclude", "-Iinclude", "-Iinclude/uapi", "-Iinclude",
                        f"tools/tests/{name}_test.c",
                        *(["net/proc.c", "net/namespace/namespace.c", "net/ipv6/state.c"]
                          if name == "udp_socket" else []),
                        "fs/vfs/mount_tree.c", "fs/vfs/lookup_cache.c", "fs/vfs/file.c", "fs/vfs/open.c", "fs/vfs/initial.c", "kernel/syscall/ipc/unix_name.c", "kernel/syscall/fs/lookup_state.c", "kernel/sched/user_namespace.c",
                        "-o", str(binary)], cwd=ROOT, check=True)
        subprocess.run([str(binary)], check=True, timeout=20)
    binary = Path(work) / "tcp_nodelay_probe"
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "tools/tests/tcp_nodelay_probe.c", "-o", str(binary)], cwd=ROOT, check=True)
    subprocess.run([str(binary)], check=True, timeout=20)
