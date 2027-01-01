#!/usr/bin/env python3
"""Exercise cgroup admission and retirement through the real scheduler."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="reliefnt-cgroup-sched-") as directory:
        binary = Path(directory) / "cgroup-scheduler"
        subprocess.run([
            "clang", "-std=c11", "-O1", "-g", "-ffunction-sections", "-fdata-sections",
            "-Wl,--gc-sections", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-D__KERNEL__", "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi", "tools/tests/cgroup_scheduler_test.c",
            "kernel/sched/pid_namespace.c",
            "fs/cgroup/hierarchy.c", "fs/cgroup/filesystem.c", "fs/security/access.c", "fs/vfs/lookup_cache.c",
            "fs/vfs/file.c", "fs/filesystems.c", "fs/mnt_idmapping.c", "fs/namespace.c",
            "fs/file.c", "kernel/syscall/fd/file.c", "kernel/sched/rt.c",
            "kernel/nsproxy.c", "kernel/locking/rtmutex.c",
            "kernel/sched/cred.c", "lib/rbtree.c", "tools/tests/host_spinlock_fixture.c",
            "tools/tests/net_namespace_fixture.c", "tools/tests/user_namespace_fixture.c",
            "tools/tests/mount_syscall_unreached.c", "tools/tests/nsfs_unreached.c",
            "-DRELIEFNT_TEST_REAL_NAMESPACE_OPERATIONS", "-DRELIEFNT_TEST_NO_VETH",
            "-o", str(binary),
        ], cwd=ROOT, check=True)
        subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=20)


if __name__ == "__main__":
    main()
