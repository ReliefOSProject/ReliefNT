/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kobject.h>

struct kobject *firmware_kobj;
EXPORT_SYMBOL_GPL(firmware_kobj);

static int __init firmware_init(void)
{
    firmware_kobj = kobject_create_and_add("firmware", NULL);
    return firmware_kobj ? 0 : -ENOMEM;
}
core_initcall(firmware_init);
