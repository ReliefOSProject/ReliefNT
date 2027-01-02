/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include <linux/errno.h>
#include <reliefnt/module.h>
#include "../../kernel/init/init.h"
#include "initcall_execution_fixture.h"

static unsigned failed, started, exited;

static int rejected(void)
{
    assert(execution_locked);
    ++failed;
    return -EIO;
}

static int following(void)
{
    assert(execution_locked && failed == 1 && warnings == 1);
    ++started;
    return 0;
}

static void stop(void)
{
    ++exited;
}

module_init(rejected);
device_initcall_sync(following);
module_exit(stop);

int main(void)
{
    assert(do_one_initcall(NULL) == -EINVAL);
    assert(do_one_initcall(rejected) == -EIO && !execution_locked);
    assert(failed == 1 && !warnings);
    failed = 0;

    do_initcalls();
    assert(failed == 1 && started == 1 && warnings == 1 && !exited);
    assert(!execution_locked);
    puts("PASS builtin initcalls preserve errors, continue to later initializers and ignore exits");
}
