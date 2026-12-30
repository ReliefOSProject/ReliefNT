/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/sysctl.h>

static struct ctl_table printk_sysctls[] = {
    {
        .procname = "printk", .data = console_printk, .maxlen = sizeof(console_printk),
        .mode = 0644, .proc_handler = proc_dointvec,
    },
};

static int __init printk_sysctl_init(void)
{
    register_sysctl_init("kernel", printk_sysctls);
    return 0;
}
subsys_initcall(printk_sysctl_init);
