/* SPDX-License-Identifier: Apache-2.0 */
#include "init.h"
#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include <reliefnt/lock.h>

extern initcall_entry_t __initcall_start[], __initcall_end[];
extern initcall_entry_t __initcall0_start[], __initcall1_start[], __initcall2_start[];
extern initcall_entry_t __initcall3_start[], __initcall4_start[], __initcall5_start[];
extern initcall_entry_t __initcall6_start[], __initcall7_start[];

static initcall_entry_t *const initcall_levels[] __initconst = {
    __initcall_start, __initcall0_start, __initcall1_start, __initcall2_start,
    __initcall3_start, __initcall4_start, __initcall5_start, __initcall6_start,
    __initcall7_start, __initcall_end,
};

/** @brief Execute one Linux initcall with the boot CPU's execution context.
 * @param fn Function registered in a linker-owned initcall section.
 * @return Initializer status. No module or bus registry lock spans the call.
 */
int __init do_one_initcall(initcall_t fn)
{
    if (!fn) return -EINVAL;
    unsigned long flags;
    kernel_execution_lock_irqsave(&flags);
    int ret = fn();
    kernel_execution_unlock_irqrestore(flags);
    return ret;
}

/** @brief Run the early and numbered initcalls once, preserving link order.
 * Boot CPU only, before secondary CPUs and user tasks are started.
 */
void __init do_initcalls(void)
{
    for (unsigned int level = 0; level + 1 < ARRAY_SIZE(initcall_levels); ++level) {
        for (initcall_entry_t *entry = initcall_levels[level]; entry < initcall_levels[level + 1]; ++entry) {
            initcall_t fn = initcall_from_entry(entry);
            int ret = do_one_initcall(fn);
            if (ret < 0) pr_warn("[init] initcall %p returned %d\n", (void *)fn, ret);
        }
    }
}
