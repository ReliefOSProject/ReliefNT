/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include "../../kernel/init/init.h"
#include "initcall_execution_fixture.h"

static unsigned step;

static int start_devices(void)
{
    assert(execution_locked && step++ == 4);
    return 0;
}
device_initcall(start_devices);

static int start_filesystems(void)
{
    assert(execution_locked && step++ == 2);
    return 0;
}
fs_initcall(start_filesystems);

static int start_subsystems(void)
{
    assert(execution_locked && step++ == 1);
    return 0;
}
subsys_initcall(start_subsystems);

static int start_root(void)
{
    assert(execution_locked && step++ == 3);
    return 0;
}
rootfs_initcall(start_root);

static int start_early(void)
{
    assert(execution_locked && step++ == 0);
    return 0;
}
early_initcall(start_early);

int main(void)
{
    do_initcalls();
    assert(step == 5 && !execution_locked && !warnings);
    puts("PASS initcall order: early, subsystems, filesystems, rootfs, devices");
}
