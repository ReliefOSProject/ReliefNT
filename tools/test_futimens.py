#!/usr/bin/env python3
"""Test production fd timestamp handling and its Linux syscall reference."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TMP = Path(os.environ.get("TMPDIR", str(ROOT / "out" / "tmp")))
TMP.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix='futimens-', dir=TMP) as directory:
    for name, flags in (
        ('futimens_test', ['-D__KERNEL__', '-O1', '-g', '-gdwarf-4',
                          '-ffunction-sections', '-fdata-sections',
                          '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                          '-mllvm', '-asan-globals=0', '-Wl,--gc-sections',
                          '-I.', '-Itools/tests/host-include', '-Iinclude', '-Iinclude/uapi']),
        ('futimens_runtime_probe', ['-O2', '-Wall', '-Wextra', '-Werror']),
    ):
        binary = Path(directory) / name
        sources = []
        if name == 'futimens_test':
            sources = [
                'tools/tests/host_spinlock_fixture.c', 'tools/tests/user_namespace_fixture.c',
                'kernel/syscall/fs/filesystem.c', 'kernel/syscall/fs/timestamps.c',
                'kernel/syscall/fs/path.c', 'kernel/syscall/fs/lookup_state.c',
                'kernel/syscall/fd/descriptor.c', 'fs/file.c', 'kernel/sched/fs.c',
                'kernel/sched/cred.c', 'kernel/sched/lookup.c', 'kernel/sched/session.c',
                'kernel/user_namespace.c', 'fs/namespace.c', 'fs/mnt_idmapping.c', 'lib/rbtree.c',
                'fs/vfs/mount_tree.c', 'fs/vfs/mount_table.c', 'fs/vfs/lookup_cache.c',
                'fs/vfs/path.c', 'fs/vfs/dentry.c', 'fs/vfs/attributes.c',
                'fs/vfs/file.c', 'fs/vfs/open.c',
                'fs/tmpfs/core.c', 'mm/physical/proc.c', 'fs/security/access.c',
            ]
        subprocess.run(['clang', '-std=c11', *flags, f'tools/tests/{name}.c', *sources, '-o', str(binary)],
                       cwd=ROOT, env={**os.environ, 'TMPDIR': str(TMP)}, check=True)
        subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=30)
