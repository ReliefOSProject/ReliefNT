#!/usr/bin/env python3
"""Run kernel CPU, SMBIOS, sysfs and procfs inventory parsers on the host."""
from pathlib import Path
import subprocess
import os
ROOT = Path(__file__).resolve().parents[1]
WORK = Path(os.environ.get("RELIEFNT_TEST_OUT", ROOT / "out/linux-inventory"))
def run(command, **kwargs):
    return subprocess.run([str(x) for x in command], cwd=ROOT, check=True, **kwargs)
def host():
    executable=WORK/'inventory-host'
    run(['cc','-std=c11','-O1','-g','-fsanitize=address,undefined','-ffunction-sections','-fdata-sections','-Wl,--gc-sections',
         '-Iinclude','-Iinclude','-Iinclude/uapi',
         '-Iinclude','tools/tests/linux_inventory_test.c',"kernel/printk/policy.c", 'fs/vfs/mount_tree.c', 'fs/vfs/lookup_cache.c',
         'fs/vfs/path.c','fs/vfs/mount_table.c','fs/vfs/file.c','fs/vfs/open.c','fs/vfs/pseudo.c', 'fs/vfs/attributes.c','fs/proc/mount.c','fs/nsfs/namespace.c','fs/proc/views.c','kernel/syscall/fd/proc.c','fs/vfs/exec_file.c',
         'fs/sysfs/mount.c','fs/sysfs/network.c','fs/sysfs/input.c','drivers/tty/input/input.c',
         'fs/sysfs/uevent.c','net/interface/state.c','fs/sysfs/parameters.c','kernel/params/value.c','kernel/params/arguments.c','kernel/params/builtin.c','kernel/params/registry.c','kernel/sched/identity.c','kernel/sched/user_namespace.c','kernel/init/uts.c','net/namespace/namespace.c','net/ipv6/state.c','fs/security/access.c',
         'kernel/sched/pid_namespace.c', 'kernel/sched/task.c',
         'kernel/syscall/event/timerfd.c', '-o', executable])
    run([executable])

if __name__ == "__main__":
    WORK.mkdir(parents=True, exist_ok=True)
    host()
