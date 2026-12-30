/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kobject.h>

struct kobject *kernel_kobj;
EXPORT_SYMBOL_GPL(kernel_kobj);

static int __init ksysfs_init(void)
{
    kernel_kobj = kobject_create_and_add("kernel", NULL);
    return kernel_kobj ? 0 : -ENOMEM;
}
core_initcall(ksysfs_init);
