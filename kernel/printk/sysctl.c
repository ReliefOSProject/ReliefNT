/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/sysctl.h>
#include <linux/user_namespace.h>
#include <reliefnt/sched.h>

extern int dmesg_restrict;
extern proc_handler devkmsg_sysctl_set_loglvl;
extern proc_handler printk_sysctl_set_levels;
extern proc_handler printk_sysctl_set_restrict;

/**
 * @brief Check the global administration capability before changing dmesg policy.
 * @param table Registered sysctl descriptor. @param write Select a write when nonzero.
 * @param buf Transfer buffer. @param len Transfer length. @param pos File offset.
 * @return Zero on success or a negative error code.
 */
static int printk_sysctl_restrict_sysadmin(const struct ctl_table *table, int write,
                                         void *buf, size_t *len, loff_t *pos)
{
    if (write && !task_ns_capable(sched_current_task(), NULL, CAP_SYS_ADMIN)) return -EPERM;
    return printk_sysctl_set_restrict(table, write, buf, len, pos);
}

static struct ctl_table printk_sysctls[] = {
    {
        .procname = "printk", .data = console_printk, .maxlen = sizeof(console_printk),
        .mode = 0644, .proc_handler = printk_sysctl_set_levels,
    },
    {
        .procname = "dmesg_restrict", .data = &dmesg_restrict, .maxlen = sizeof(int),
        .mode = 0644, .proc_handler = printk_sysctl_restrict_sysadmin,
    },
    {
        .procname = "printk_devkmsg", .maxlen = sizeof("ratelimit"),
        .mode = 0644, .proc_handler = devkmsg_sysctl_set_loglvl,
    },
};

/**
 * @brief Register the printk controls with the common proc-sysctl framework.
 * @return Zero once registration has been attempted.
 */
static int __init printk_sysctl_init(void)
{
    register_sysctl_init("kernel", printk_sysctls);
    return 0;
}
subsys_initcall(printk_sysctl_init);
