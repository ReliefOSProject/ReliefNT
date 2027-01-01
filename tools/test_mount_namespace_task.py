#!/usr/bin/env python3
"""Exercise namespace syscalls through the native nsproxy, VFS and nsfs."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCES = (
    "tools/tests/mount_namespace_task_test.c", "tools/tests/host_spinlock_fixture.c",
    "tools/tests/user_namespace_fixture.c", "tools/tests/net_namespace_fixture.c",
    "tools/tests/mount_syscall_unreached.c",
    "kernel/syscall/fd/descriptor.c", "kernel/syscall/fd/file.c",
    "kernel/syscall/process/clone.c", "kernel/syscall/process/setns.c",
    "kernel/sched/core.c", "kernel/sched/clone.c", "kernel/sched/cred.c", "kernel/sched/exec.c",
    "kernel/sched/fair.c", "kernel/sched/rt.c",
    "kernel/sched/fs.c", "kernel/sched/identity.c", "kernel/sched/oom.c", "kernel/sched/tables.c",
    "kernel/sched/signal.c", "kernel/sched/task.c", "kernel/sched/lookup.c", "kernel/sched/session.c",
    "kernel/sched/user_namespace_task.c", "kernel/sched/pid_namespace.c",
    "kernel/nsproxy.c", "kernel/user_namespace.c", "kernel/utsname.c",
    "net/core/net_namespace.c", "net/ipv6/state.c", "fs/security/access.c",
    "fs/file.c", "fs/filesystems.c", "fs/namespace.c", "fs/nsfs.c", "fs/libfs.c", "fs/file_table.c", "fs/vfs/mount_tree.c", "fs/vfs/mount_table.c",
    "fs/vfs/dentry.c", "fs/vfs/pseudo.c", "fs/vfs/file.c", "fs/vfs/open.c",
    "fs/vfs/attributes.c", "fs/vfs/lookup_cache.c", "fs/vfs/path.c",
    "fs/mnt_idmapping.c", "lib/rbtree.c",
)

with tempfile.TemporaryDirectory(prefix="reliefnt-mount-namespace-task-") as directory:
    output = Path(directory) / "mount-namespace-task"
    layout = Path(directory) / "initcalls.ld"
    layout.write_text(
        "SECTIONS { fixture_init : { nsfs_initcall = .; KEEP(*(.initcall5.init)) } } "
        "INSERT AFTER .data;\n"
    )
    subprocess.run([
        "clang", "-std=c11", "-O1", "-g", "-gdwarf-4", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
        "-fno-pie", "-no-pie", "-D__KERNEL__", "-DRELIEFNT_TEST_REAL_NAMESPACE_OPERATIONS",
        "-DRELIEFNT_TEST_NO_VETH",
        "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
        "-Wl,-T," + str(layout), *SOURCES, "-o", str(output),
    ], cwd=ROOT, check=True)
    subprocess.run([str(output)], cwd=ROOT, check=True, timeout=20)
