/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/sysctl.h>
#include <linux/user_namespace.h>
#include <reliefnt/sched.h>

extern int dmesg_restrict;
extern proc_handler devkmsg_sysctl_set_loglvl;

static int proc_dointvec_minmax_sysadmin(const struct ctl_table *table, int write,
                                         void *buf, size_t *len, loff_t *pos)
{
    if (write && !task_ns_capable(sched_current_task(), NULL, CAP_SYS_ADMIN)) return -EPERM;
    return proc_dointvec_minmax(table, write, buf, len, pos);
}

static struct ctl_table printk_sysctls[] = {
    {
        .procname = "printk", .data = console_printk, .maxlen = sizeof(console_printk),
        .mode = 0644, .proc_handler = proc_dointvec,
    },
    {
        .procname = "dmesg_restrict", .data = &dmesg_restrict, .maxlen = sizeof(int),
        .mode = 0644, .proc_handler = proc_dointvec_minmax_sysadmin,
        .extra1 = SYSCTL_ZERO, .extra2 = SYSCTL_ONE,
    },
    {
        .procname = "printk_devkmsg", .maxlen = sizeof("ratelimit"),
        .mode = 0644, .proc_handler = devkmsg_sysctl_set_loglvl,
    },
};

static int __init printk_sysctl_init(void)
{
    register_sysctl_init("kernel", printk_sysctls);
    return 0;
}
subsys_initcall(printk_sysctl_init);
