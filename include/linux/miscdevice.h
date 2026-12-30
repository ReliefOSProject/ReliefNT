/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_MISCDEVICE_H
#define _LINUX_MISCDEVICE_H

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/major.h>

#define RTC_MINOR 135
#define WATCHDOG_MINOR 130
#define TUN_MINOR 200
#define FUSE_MINOR 229
#define MAPPER_CTRL_MINOR 236
#define MISC_DYNAMIC_MINOR 255

struct miscdevice {
    int minor;
    const char *name;
    const struct file_operations *fops;
    struct list_head list;
    struct device *parent;
    struct device *this_device;
    const struct attribute_group **groups;
    const char *nodename;
    umode_t mode;
};

/** @brief Register a minor on the misc major. Storage must survive until deregistration. */
int misc_register(struct miscdevice *misc);
void misc_deregister(struct miscdevice *misc);

#define builtin_misc_device(dev) \
    static int __init dev##_init(void) { return misc_register(&(dev)); } \
    device_initcall(dev##_init)
#define module_misc_device(dev) module_driver(dev, misc_register, misc_deregister)

#endif
