#!/usr/bin/env python3
"""Run native Linux socket batch contracts and the kernel's batch state machine."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefos-mmsg-") as directory:
    output = str(Path(directory) / "socket_batch")
    subprocess.run(["cc", "-std=c11", "-g", "-O1", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-ffunction-sections", "-fdata-sections",
                    "-Wl,--gc-sections", "-fno-pie", "-no-pie", "-Iinclude", "-Iinclude/uapi",
                    "tools/tests/socket_batch_test.c", "-o", output],
                   cwd=root, check=True)
    subprocess.run([output], cwd=root, check=True, timeout=20)
    output = str(Path(directory) / "socket_batch_unix")
    subprocess.run(["cc", "-std=c11", "-g", "-O1", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-ffunction-sections", "-fdata-sections",
                    "-Wl,--gc-sections", "-fno-pie", "-no-pie", "-D__KERNEL__",
                    "-DRELIEFNT_TEST_NO_VETH", "-Itools/tests/host-include", "-Iinclude",
                    "-Iinclude/uapi", "tools/tests/socket_batch_unix_test.c",
                    "tools/tests/host_spinlock_fixture.c", "tools/tests/user_namespace_fixture.c",
                    "tools/tests/net_namespace_fixture.c", "kernel/user_namespace.c",
                    "net/core/net_namespace.c", "net/ipv6/state.c", "fs/mnt_idmapping.c",
                    "fs/filesystems.c", "fs/namespace.c", "fs/vfs/mount_tree.c", "fs/vfs/lookup_cache.c",
                    "fs/vfs/path.c", "fs/vfs/file.c", "fs/vfs/open.c", "fs/vfs/initial.c",
                    "lib/rbtree.c",
                    "kernel/syscall/fd/file.c", "kernel/syscall/ipc/unix_name.c",
                    "tools/tests/mount_syscall_unreached.c", "tools/tests/nsfs_unreached.c",
                    "tools/tests/socket_batch_fixture.c",
                    "kernel/syscall/fs/lookup_state.c",
                    "-o", output],
                   cwd=root, check=True)
    subprocess.run([output], cwd=root, check=True, timeout=20)
    output = str(Path(directory) / "socket_batch_abi")
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra",
                    "tools/tests/socket_batch_abi_test.c", "-o", output], cwd=root, check=True)
    subprocess.run([output], cwd=root, check=True, timeout=20)
