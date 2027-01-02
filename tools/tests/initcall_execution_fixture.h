/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_TEST_INITCALL_EXECUTION_FIXTURE_H
#define RELIEFNT_TEST_INITCALL_EXECUTION_FIXTURE_H

#include <assert.h>
#include <linux/printk.h>
#include <reliefnt/lock.h>

static unsigned warnings;
static bool execution_locked;

void kernel_execution_lock_irqsave(uint64_t *flags)
{
    assert(!execution_locked);
    *flags = 0x200;
    execution_locked = true;
}

void kernel_execution_unlock_irqrestore(uint64_t flags)
{
    assert(execution_locked && flags == 0x200);
    execution_locked = false;
}

int _printk(const char *format, ...)
{
    assert(printk_get_level(format) == '4');
    assert(!execution_locked);
    ++warnings;
    return 0;
}

#endif
