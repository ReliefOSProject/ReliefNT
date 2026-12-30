/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/miscdevice.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/idr.h>
#include <linux/mutex.h>
#include <linux/sprintf.h>

#define DYNAMIC_MINORS 128

static LIST_HEAD(misc_list);
static DEFINE_MUTEX(misc_mtx);
static DEFINE_IDA(misc_minors_ida);

static struct miscdevice *misc_find(unsigned int minor)
{
    struct miscdevice *dev;
    list_for_each_entry(dev, &misc_list, list)
        if ((unsigned int)dev->minor == minor)
            return dev;
    return NULL;
}

/* Allocate 127 down to 0, then use the extended minor range. Reserve
 * explicitly assigned minors in the same allocator to avoid aliases. */
static int misc_minor_alloc(int minor)
{
    if (minor == MISC_DYNAMIC_MINOR) {
        int id = ida_alloc_max(&misc_minors_ida, DYNAMIC_MINORS - 1, GFP_KERNEL);
        if (id >= 0)
            return DYNAMIC_MINORS - 1 - id;
        if (id != -ENOSPC)
            return id;
        return ida_alloc_range(&misc_minors_ida, MISC_DYNAMIC_MINOR + 1, MINORMASK, GFP_KERNEL);
    }
    if (minor < 0 || (unsigned int)minor > MINORMASK)
        return -EINVAL;
    if (misc_find(minor))
        return -EBUSY;
    int slot = minor < DYNAMIC_MINORS ? DYNAMIC_MINORS - 1 - minor : minor;
    int ret = ida_alloc_range(&misc_minors_ida, slot, slot, GFP_KERNEL);
    return ret < 0 ? ret : minor;
}

static void misc_minor_free(int minor)
{
    ida_free(&misc_minors_ida, minor < DYNAMIC_MINORS ? DYNAMIC_MINORS - 1 - minor : minor);
}

static int misc_open(struct inode *inode, struct file *file)
{
    int rc = -ENODEV;
    mutex_lock(&misc_mtx);
    struct miscdevice *misc = misc_find(iminor(inode));
    const struct file_operations *ops = misc ? fops_get(misc->fops) : NULL;
    if (ops) {
        file->private_data = misc;
        replace_fops(file, ops);
        rc = ops->open ? ops->open(inode, file) : 0;
    }
    mutex_unlock(&misc_mtx);
    return rc;
}

static char *misc_devnode(const struct device *dev, umode_t *mode)
{
    const struct miscdevice *misc = dev_get_drvdata(dev);
    if (mode && misc->mode)
        *mode = misc->mode;
    return misc->nodename ? kasprintf(GFP_KERNEL, "%s", misc->nodename) : NULL;
}

static const struct class misc_class = { .name = "misc", .devnode = misc_devnode };
static const struct file_operations misc_fops = { .open = misc_open };

int misc_register(struct miscdevice *misc)
{
    if (!misc || !misc->name || !*misc->name || !misc->fops)
        return -EINVAL;
    mutex_lock(&misc_mtx);
    int old = misc->minor;
    int ret = misc_minor_alloc(old);
    if (ret < 0)
        goto out;
    misc->minor = ret;
    INIT_LIST_HEAD(&misc->list);
    struct device *dev = device_create_with_groups(&misc_class, misc->parent,
        MKDEV(MISC_MAJOR, misc->minor), misc, misc->groups, "%s", misc->name);
    if (IS_ERR(dev)) {
        misc_minor_free(misc->minor);
        misc->minor = old;
        ret = PTR_ERR(dev);
        goto out;
    }
    misc->this_device = dev;
    list_add(&misc->list, &misc_list);
    ret = 0;
out:
    mutex_unlock(&misc_mtx);
    return ret;
}
EXPORT_SYMBOL(misc_register);

void misc_deregister(struct miscdevice *misc)
{
    mutex_lock(&misc_mtx);
    if (misc && misc_find(misc->minor) == misc) {
        list_del_init(&misc->list);
        device_unregister(misc->this_device);
        misc->this_device = NULL;
        misc_minor_free(misc->minor);
    }
    mutex_unlock(&misc_mtx);
}
EXPORT_SYMBOL(misc_deregister);

static int __init misc_init(void)
{
    int rc = class_register(&misc_class);
    if (rc)
        return rc;
    rc = __register_chrdev(MISC_MAJOR, 0, MINORMASK + 1, "misc", &misc_fops);
    if (rc)
        class_unregister(&misc_class);
    return rc;
}
subsys_initcall(misc_init);
