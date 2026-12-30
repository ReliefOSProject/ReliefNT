/* SPDX-License-Identifier: Apache-2.0 */
#include "base.h"
#include "power/power.h"
#include <linux/workqueue.h>
#include <linux/init.h>
#include <linux/async.h>
#include <linux/compiler.h>
#include <linux/acpi.h>
#include <linux/blkdev.h>
#include <linux/sprintf.h>
#include <linux/err.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <reliefnt/export.h>
#include <linux/slab.h>

static struct kset *devices_kset;
static struct kobject *virtual_dir;
static const struct kobj_type device_ktype;

const char *dev_driver_string(const struct device *dev)
{
    const struct device_driver *driver = __atomic_load_n(&dev->driver, __ATOMIC_ACQUIRE);
    if (driver) return driver->name;
    if (dev->bus) return dev->bus->name;
    return dev->class ? dev->class->name : "";
}
EXPORT_SYMBOL(dev_driver_string);

static int dev_uevent_filter(const struct kobject *obj)
{
    if (obj->ktype != &device_ktype)
        return 0;
    const struct device *dev = kobj_to_dev(obj);
    return dev->bus || dev->class;
}

static const char *dev_uevent_name(const struct kobject *obj)
{
    const struct device *dev = kobj_to_dev(obj);
    return dev->bus ? dev->bus->name : dev->class->name;
}

static int dev_uevent(const struct kobject *obj, struct kobj_uevent_env *env)
{
    const struct device *dev = kobj_to_dev(obj);
    int ret = 0;
    if (MAJOR(dev->devt)) {
        const char *tmp = NULL;
        umode_t mode = 0;
        kuid_t uid = GLOBAL_ROOT_UID;
        kgid_t gid = GLOBAL_ROOT_GID;
        const char *path = device_get_devnode(dev, &mode, &uid, &gid, &tmp);
        if (!path)
            return -ENOMEM;
        ret = add_uevent_var(env, "MAJOR=%u", MAJOR(dev->devt));
        if (!ret) ret = add_uevent_var(env, "MINOR=%u", MINOR(dev->devt));
        if (!ret) ret = add_uevent_var(env, "DEVNAME=%s", path);
        kfree(tmp);
        if (!ret && mode) ret = add_uevent_var(env, "DEVMODE=%#o", mode & 0777);
        if (!ret && __kuid_val(uid)) ret = add_uevent_var(env, "DEVUID=%u", __kuid_val(uid));
        if (!ret && __kgid_val(gid)) ret = add_uevent_var(env, "DEVGID=%u", __kgid_val(gid));
    }
    if (!ret && dev->type && dev->type->name)
        ret = add_uevent_var(env, "DEVTYPE=%s", dev->type->name);
    if (!ret && dev->driver)
        ret = add_uevent_var(env, "DRIVER=%s", dev->driver->name);
    if (!ret && dev->bus && dev->bus->uevent)
        ret = dev->bus->uevent(dev, env);
    if (!ret && dev->class && dev->class->dev_uevent)
        ret = dev->class->dev_uevent(dev, env);
    if (!ret && dev->type && dev->type->uevent)
        ret = dev->type->uevent(dev, env);
    return ret;
}

static const struct kset_uevent_ops device_uevent_ops = {
    .name = dev_uevent_name,
    .filter = dev_uevent_filter,
    .uevent = dev_uevent,
};

static void klist_devices_get(struct klist_node *n)
{
    get_device(to_device_private_parent(n)->device);
}

static void klist_devices_put(struct klist_node *n)
{
    put_device(to_device_private_parent(n)->device);
}

static int same_parent(struct device *dev, const void *parent)
{
    return dev->parent == parent;
}

/* A class uses one shared glue directory per physical parent. Each child
 * keeps it alive through its kobject parent, including the virtual case. */
static struct kobject *get_device_parent(struct device *dev)
{
    struct device *parent = dev->parent;
    if (!dev->class || (parent && parent->class && !dev->class->ns_type))
        return kobject_get(parent ? &parent->kobj : &devices_kset->kobj);
    struct device *sibling = class_find_device(dev->class, NULL, parent, same_parent);
    if (sibling) {
        struct kobject *dir = kobject_get(sibling->kobj.parent);
        put_device(sibling);
        return dir;
    }
    if (!parent && !virtual_dir) {
        virtual_dir = kobject_create_and_add("virtual", &devices_kset->kobj);
        if (!virtual_dir)
            return NULL;
    }
    return kobject_create_and_add(dev->class->name, parent ? &parent->kobj : virtual_dir);
}

static void device_release(struct kobject *kobj)
{
    struct device *dev = container_of(kobj, struct device, kobj);
    struct device_private *p = dev->p;
    if (p) kfree(p->deferred_probe_reason);
    if (!dev->p || !dev->p->dead) software_node_notify_remove(dev);
    devres_release_all(dev);
    mutex_destroy(&dev->mutex);
    if (dev->release)
        dev->release(dev);
    else if (dev->type && dev->type->release)
        dev->type->release(dev);
    else if (dev->class && dev->class->dev_release)
        dev->class->dev_release(dev);
    kfree(p);
}

static ssize_t dev_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%u:%u\n", MAJOR(dev->devt), MINOR(dev->devt));
}
static DEVICE_ATTR_RO(dev);

static ssize_t uevent_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    const struct kset *set = dev->kobj.kset;
    const struct kset_uevent_ops *ops = set ? set->uevent_ops : NULL;
    if (!ops || !ops->uevent || (ops->filter && !ops->filter(&dev->kobj)))
        return 0;
    struct kobj_uevent_env *env = kzalloc(sizeof(*env), GFP_KERNEL);
    if (!env)
        return -ENOMEM;
    int n = ops->uevent(&dev->kobj, env);
    if (!n) {
        for (int i = 0; i < env->envp_idx; ++i)
            n += sysfs_emit_at(buf, n, "%s\n", env->envp[i]);
    }
    kfree(env);
    return n;
}
static ssize_t uevent_store(struct device *dev, struct device_attribute *attr,
                            const char *buf, size_t count)
{
    (void)attr;
    int rc = kobject_synth_uevent(&dev->kobj, buf, count);
    return rc ? rc : (ssize_t)count;
}
static DEVICE_ATTR_RW(uevent);

static ssize_t dev_attr_show(struct kobject *kobj, struct attribute *attr, char *buf)
{
    struct device_attribute *da = container_of(attr, struct device_attribute, attr);
    return da->show ? da->show(container_of(kobj, struct device, kobj), da, buf) : -EIO;
}

static ssize_t dev_attr_store(struct kobject *kobj, struct attribute *attr, const char *buf, size_t count)
{
    struct device_attribute *da = container_of(attr, struct device_attribute, attr);
    return da->store ? da->store(container_of(kobj, struct device, kobj), da, buf, count) : -EIO;
}

static const struct sysfs_ops dev_sysfs_ops = { .show = dev_attr_show, .store = dev_attr_store };
static const struct kobj_type device_ktype = { .release = device_release, .sysfs_ops = &dev_sysfs_ops };

void device_initialize(struct device *dev)
{
    kobject_init(&dev->kobj, &device_ktype);
    mutex_init(&dev->mutex);
    dev->kobj.name = NULL;
    dev->kobj.parent = NULL;
    dev->devres_lock = (spinlock_t)__SPIN_LOCK_UNLOCKED(devres_lock);
    dev->devres = NULL;
    dev->p = NULL;
    dev->msi = (struct dev_msi_info){0};
    INIT_LIST_HEAD(&dev->dma_pools);
    INIT_LIST_HEAD(&dev->links.suppliers);
    INIT_LIST_HEAD(&dev->links.consumers);
    INIT_LIST_HEAD(&dev->links.defer_sync);
    dev->links.status = DL_DEV_NO_DRIVER;
    dev->state_synced = false;
    pm_runtime_init(dev);
}
EXPORT_SYMBOL(device_initialize);

/** @brief Set an initialized device's name in storage owned by its kobject. */
int dev_set_name(struct device *dev, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = kobject_set_name_vargs(&dev->kobj, fmt, args);
    if (!ret) dev->init_name = NULL;
    va_end(args);
    return ret;
}
EXPORT_SYMBOL_GPL(dev_set_name);

struct device *get_device(struct device *dev)
{
    return dev && kobject_get_unless_zero(&dev->kobj) ? dev : NULL;
}
EXPORT_SYMBOL(get_device);

void put_device(struct device *dev)
{
    if (dev)
        kobject_put(&dev->kobj);
}
EXPORT_SYMBOL(put_device);

int device_create_file(struct device *dev, const struct device_attribute *attr)
{
    return dev ? sysfs_create_file(&dev->kobj, &attr->attr) : 0;
}
EXPORT_SYMBOL_GPL(device_create_file);

bool device_remove_file_self(struct device *dev, const struct device_attribute *attr)
{
    return dev && attr && sysfs_remove_file_self(&dev->kobj, &attr->attr);
}
EXPORT_SYMBOL_GPL(device_remove_file_self);

void device_remove_file(struct device *dev, const struct device_attribute *attr)
{
    if (dev) sysfs_remove_file(&dev->kobj, &attr->attr);
}
EXPORT_SYMBOL_GPL(device_remove_file);

int device_create_bin_file(struct device *dev, const struct bin_attribute *attr)
{
    return dev ? sysfs_create_bin_file(&dev->kobj, attr) : -EINVAL;
}
EXPORT_SYMBOL_GPL(device_create_bin_file);

void device_remove_bin_file(struct device *dev, const struct bin_attribute *attr)
{
    if (dev) sysfs_remove_bin_file(&dev->kobj, attr);
}
EXPORT_SYMBOL_GPL(device_remove_bin_file);

int device_add_groups(struct device *dev, const struct attribute_group * const *groups)
{
    return sysfs_create_groups(&dev->kobj, groups);
}
EXPORT_SYMBOL_GPL(device_add_groups);

void device_remove_groups(struct device *dev, const struct attribute_group * const *groups)
{
    sysfs_remove_groups(&dev->kobj, groups);
}
EXPORT_SYMBOL_GPL(device_remove_groups);

int device_add_group(struct device *dev, const struct attribute_group *group)
{
    return sysfs_create_group(&dev->kobj, group);
}
EXPORT_SYMBOL_GPL(device_add_group);

void device_remove_group(struct device *dev, const struct attribute_group *group)
{
    sysfs_remove_group(&dev->kobj, group);
}
EXPORT_SYMBOL_GPL(device_remove_group);

struct kobject *dev_char_kobj;
struct kobject *dev_block_kobj;
static struct kobject *dev_kobj, *block_kobj;
EXPORT_SYMBOL_GPL(dev_char_kobj);
EXPORT_SYMBOL_GPL(dev_block_kobj);

static int create_sys_dev_entry(struct device *dev)
{
    if (!dev_kobj) dev_kobj = kobject_create_and_add("dev", NULL);
    if (!dev_kobj) return -ENOMEM;
    if (!dev_char_kobj) dev_char_kobj = kobject_create_and_add("char", dev_kobj);
    if (!dev_block_kobj) dev_block_kobj = kobject_create_and_add("block", dev_kobj);
    if (!dev_char_kobj || !dev_block_kobj) return -ENOMEM;
    char name[32];
    snprintf(name, sizeof(name), "%u:%u", MAJOR(dev->devt), MINOR(dev->devt));
    return sysfs_create_link(dev->class == &block_class ? dev_block_kobj : dev_char_kobj,
                             &dev->kobj, name);
}

static int device_add_attrs(struct device *dev)
{
    int rc = device_create_file(dev, &dev_attr_uevent);
    if (!rc && dev->class) rc = device_add_groups(dev, dev->class->dev_groups);
    if (!rc && dev->type) rc = device_add_groups(dev, dev->type->groups);
    if (!rc) rc = device_add_groups(dev, dev->groups);
    if (!rc && dev->bus) rc = device_add_groups(dev, dev->bus->dev_groups);
    if (!rc && MAJOR(dev->devt)) rc = device_create_file(dev, &dev_attr_dev);
    return rc;
}

static int device_add_links(struct device *dev)
{
    struct subsys_private *cls = class_to_subsys(dev->class);
    struct subsys_private *bus = bus_to_subsys(dev->bus);
    int rc = 0;
    if (cls || bus)
        rc = sysfs_create_link(&dev->kobj, &(cls ? cls : bus)->subsys.kobj, "subsystem");
    if (!rc && cls) {
        bool partition = dev->class == &block_class && bdev_is_partition(dev_to_bdev(dev));
        if (dev->parent && !partition)
            rc = sysfs_create_link(&dev->kobj, &dev->parent->kobj, "device");
        if (!rc) rc = sysfs_create_link(&cls->subsys.kobj, &dev->kobj, dev_name(dev));
        if (!rc && dev->class == &block_class && !partition) {
            if (!block_kobj) block_kobj = kobject_create_and_add("block", NULL);
            rc = block_kobj ? sysfs_create_link(block_kobj, &dev->kobj, dev_name(dev)) : -ENOMEM;
        }
    }
    if (!rc && bus)
        rc = sysfs_create_link(&bus->devices_kset->kobj, &dev->kobj, dev_name(dev));
    if (!rc && MAJOR(dev->devt)) rc = create_sys_dev_entry(dev);
    return rc;
}

static void device_remove_links(struct device *dev)
{
    struct subsys_private *cls = class_to_subsys(dev->class);
    struct subsys_private *bus = bus_to_subsys(dev->bus);
    if (MAJOR(dev->devt)) {
        char name[32];
        snprintf(name, sizeof(name), "%u:%u", MAJOR(dev->devt), MINOR(dev->devt));
        sysfs_delete_link(dev->class == &block_class ? dev_block_kobj : dev_char_kobj,
                          &dev->kobj, name);
    }
    if (bus) sysfs_delete_link(&bus->devices_kset->kobj, &dev->kobj, dev_name(dev));
    if (cls) sysfs_delete_link(&cls->subsys.kobj, &dev->kobj, dev_name(dev));
    if (dev->class == &block_class && block_kobj)
        sysfs_delete_link(block_kobj, &dev->kobj, dev_name(dev));
}

static int device_private_init(struct device *dev)
{
    struct device_private *p = kzalloc(sizeof(*p), GFP_KERNEL);
    if (!p) return -ENOMEM;
    p->device = dev;
    klist_init(&p->klist_children, klist_devices_get, klist_devices_put);
    INIT_LIST_HEAD(&p->deferred_probe);
    dev->p = p;
    return 0;
}

int device_add(struct device *dev)
{
    if (!dev || !kref_read(&dev->kobj.kref) || !dev_name(dev) || !dev_name(dev)[0] || dev->parent == dev)
        return -EINVAL;
    if (device_is_registered(dev) || (dev->p && dev->p->dead))
        return -EBUSY;
    if (dev->bus && !bus_to_subsys(dev->bus)) return -ENODEV;
    if (dev->class && !class_is_registered(dev->class)) return -EINVAL;
    if (dev->init_name) {
        int ret = dev_set_name(dev, "%s", dev->init_name);
        if (ret) return ret;
    }
    if (dev->parent && !device_is_registered(dev->parent))
        return -ENODEV;
    if (!devices_kset) {
        devices_kset = kset_create_and_add("devices", &device_uevent_ops, NULL);
        if (!devices_kset)
            return -ENOMEM;
    }
    if (!dev->p) {
        int rc = device_private_init(dev);
        if (rc) return rc;
    }
    dev->kobj.kset = devices_kset;
    struct kobject *parent = get_device_parent(dev);
    if (!parent)
        return -ENOMEM;
    int ret = kobject_add(&dev->kobj, parent, NULL);
    kobject_put(parent);
    if (ret)
        return ret;
    ret = device_add_attrs(dev);
    if (!ret) ret = device_add_links(dev);
    if (!ret) ret = dpm_sysfs_add(dev);
    if (!ret && MAJOR(dev->devt)) ret = devtmpfs_create_node(dev);
    if (ret) {
        device_remove_links(dev);
        kobject_del(&dev->kobj);
        return ret;
    }
    if (dev->bus)
        klist_add_tail(&dev->p->knode_bus, &bus_to_subsys(dev->bus)->klist_devices);
#ifdef CONFIG_ACPI
    if (dev->bus && dev->bus != &acpi_bus_type && ACPI_COMPANION(dev))
        acpi_bind_one(dev, NULL);
#endif
    software_node_notify(dev);
    bus_notify(dev, BUS_NOTIFY_ADD_DEVICE);
    kobject_uevent(&dev->kobj, KOBJ_ADD);
    /* The device remains registered if every matching probe declines it. */
    bus_probe_device(dev);
    if (dev->parent)
        klist_add_tail(&dev->p->knode_parent, &dev->parent->p->klist_children);
    if (dev->class) {
        klist_add_tail(&dev->p->knode_class, &class_to_subsys(dev->class)->klist_devices);
        class_interfaces_add_dev(dev);
    }
    return 0;
}
EXPORT_SYMBOL(device_add);

void device_del(struct device *dev)
{
    if (!dev || !device_is_registered(dev)) return;
    device_lock(dev);
    if (dev->p->dead) {
        device_unlock(dev);
        return;
    }
    dev->p->dead = true;
    device_unlock(dev);
    bus_notify(dev, BUS_NOTIFY_DEL_DEVICE);
    if (dev->parent) klist_del(&dev->p->knode_parent);
    if (dev->class) {
        class_interfaces_remove_dev(dev);
        klist_del(&dev->p->knode_class);
    }
    if (dev->bus) klist_del(&dev->p->knode_bus);
    if (MAJOR(dev->devt)) devtmpfs_delete_node(dev);
    driver_deferred_probe_del(dev);
    dpm_sysfs_remove(dev);
    device_release_driver(dev);
    pm_runtime_remove(dev);
    device_links_purge(dev);
    software_node_notify_remove(dev);
#ifdef CONFIG_ACPI
    if (dev->bus && dev->bus != &acpi_bus_type && ACPI_COMPANION(dev))
        acpi_unbind_one(dev);
#endif
    device_remove_links(dev);
    bus_notify(dev, BUS_NOTIFY_REMOVED_DEVICE);
    kobject_uevent(&dev->kobj, KOBJ_REMOVE);
    kobject_del(&dev->kobj);
}
EXPORT_SYMBOL(device_del);

int device_register(struct device *dev)
{
    device_initialize(dev);
    return device_add(dev);
}
EXPORT_SYMBOL(device_register);

void device_unregister(struct device *dev)
{
    if (dev && device_is_registered(dev) && !dev->p->dead) {
        device_del(dev);
        put_device(dev);
    }
}
EXPORT_SYMBOL(device_unregister);

int device_match_name(struct device *dev, const void *data)
{
    return sysfs_streq(dev_name(dev), data);
}
EXPORT_SYMBOL_GPL(device_match_name);

int device_match_devt(struct device *dev, const void *data)
{
    return dev->devt == *(const dev_t *)data;
}
EXPORT_SYMBOL_GPL(device_match_devt);

int device_match_any(struct device *dev, const void *data)
{
    (void)dev;
    (void)data;
    return 1;
}
EXPORT_SYMBOL_GPL(device_match_any);

static int walk_children(struct device *parent, void *data, int (*fn)(struct device *, void *),
                         bool reverse)
{
    if (!parent || !parent->p) return 0;
    struct klist_iter iter;
    struct klist_node *n;
    int rc = 0;
    klist_iter_init(&parent->p->klist_children, &iter);
    while ((n = reverse ? klist_prev(&iter) : klist_next(&iter))) {
        rc = fn(to_device_private_parent(n)->device, data);
        if (rc) break;
    }
    klist_iter_exit(&iter);
    return rc;
}

int device_for_each_child(struct device *parent, void *data, int (*fn)(struct device *, void *))
{
    return walk_children(parent, data, fn, false);
}
EXPORT_SYMBOL_GPL(device_for_each_child);

int device_for_each_child_reverse(struct device *parent, void *data, int (*fn)(struct device *, void *))
{
    return walk_children(parent, data, fn, true);
}
EXPORT_SYMBOL_GPL(device_for_each_child_reverse);

int device_for_each_child_reverse_from(struct device *parent, struct device *from,
                                        const void *data, int (*fn)(struct device *, const void *))
{
    if (!parent || !parent->p) return 0;
    struct klist_iter iter;
    struct klist_node *n;
    int rc = 0;
    klist_iter_init_node(&parent->p->klist_children, &iter,
                         from ? &from->p->knode_parent : NULL);
    while ((n = klist_prev(&iter))) {
        rc = fn(to_device_private_parent(n)->device, data);
        if (rc) break;
    }
    klist_iter_exit(&iter);
    return rc;
}
EXPORT_SYMBOL_GPL(device_for_each_child_reverse_from);

struct device *device_find_child(struct device *parent, void *data, int (*match)(struct device *, void *))
{
    if (!parent || !parent->p) return NULL;
    struct klist_iter iter;
    struct klist_node *n;
    struct device *found = NULL;
    klist_iter_init(&parent->p->klist_children, &iter);
    while ((n = klist_next(&iter))) {
        struct device *dev = to_device_private_parent(n)->device;
        if (match(dev, data)) { found = get_device(dev); break; }
    }
    klist_iter_exit(&iter);
    return found;
}
EXPORT_SYMBOL_GPL(device_find_child);

static int child_match_name(struct device *dev, void *data)
{
    return device_match_name(dev, data);
}

struct device *device_find_child_by_name(struct device *parent, const char *name)
{
    return device_find_child(parent, (void *)name, child_match_name);
}
EXPORT_SYMBOL_GPL(device_find_child_by_name);

static int child_match_any(struct device *dev, void *data)
{
    return device_match_any(dev, data);
}

struct device *device_find_any_child(struct device *parent)
{
    return device_find_child(parent, NULL, child_match_any);
}
EXPORT_SYMBOL_GPL(device_find_any_child);

static void device_create_release(struct device *dev) { kfree(dev); }

static struct device *device_create_groups_vargs(const struct class *cls, struct device *parent,
                                                 dev_t devt, void *data,
                                                 const struct attribute_group **groups,
                                                 const char *fmt, va_list args)
{
    if (IS_ERR_OR_NULL(cls)) return ERR_PTR(-ENODEV);
    struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev) return ERR_PTR(-ENOMEM);
    device_initialize(dev);
    dev->class = cls;
    dev->devt = devt;
    dev->parent = parent;
    dev->groups = groups;
    dev->release = device_create_release;
    dev_set_drvdata(dev, data);
    int ret = kobject_set_name_vargs(&dev->kobj, fmt, args);
    if (!ret) dev->init_name = NULL;
    if (!ret) ret = device_add(dev);
    if (ret) {
        put_device(dev);
        return ERR_PTR(ret);
    }
    return dev;
}

/** @brief Create a class device and publish its device number after naming it. */
struct device *device_create(const struct class *cls, struct device *parent, dev_t devt,
                             void *data, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    struct device *dev = device_create_groups_vargs(cls, parent, devt, data, NULL, fmt, args);
    va_end(args);
    return dev;
}
EXPORT_SYMBOL_GPL(device_create);

struct device *device_create_with_groups(const struct class *cls, struct device *parent,
                                         dev_t devt, void *data,
                                         const struct attribute_group **groups,
                                         const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    struct device *dev = device_create_groups_vargs(cls, parent, devt, data, groups, fmt, args);
    va_end(args);
    return dev;
}
EXPORT_SYMBOL_GPL(device_create_with_groups);

/** @brief Unpublish a class device and drop the creation reference. */
void device_destroy(const struct class *cls, dev_t devt)
{
    struct device *dev = class_find_device_by_devt(cls, devt);
    if (dev) {
        device_unregister(dev);
        put_device(dev);
    }
}
EXPORT_SYMBOL_GPL(device_destroy);

int dev_vprintk_emit(int level, const struct device *dev, const char *fmt, va_list args)
{
    struct dev_printk_info info = { 0 };
    if (dev) {
        if (dev->bus) strscpy(info.subsystem, dev->bus->name);
        else if (dev->class) strscpy(info.subsystem, dev->class->name);
        if (dev_name(dev)) strscpy(info.device, dev_name(dev));
    }
    return vprintk_emit(0, level, &info, fmt, args);
}
EXPORT_SYMBOL(dev_vprintk_emit);

int dev_printk_emit(int level, const struct device *dev, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = dev_vprintk_emit(level, dev, fmt, args);
    va_end(args);
    return ret;
}
EXPORT_SYMBOL(dev_printk_emit);

static void dev_printk_level(int level, const struct device *dev, const char *fmt, va_list args)
{
    char message[640];
    vscnprintf(message, sizeof(message), fmt, args);
    const char *name = dev ? dev_name(dev) : NULL;
    dev_printk_emit(level, dev, "%s %s: %s", dev ? dev_driver_string(dev) : "",
                    name ? name : "(null)", message);
}

void _dev_printk(const char *level, const struct device *dev, const char *fmt, ...)
{
    int severity = printk_get_level(level);
    va_list args;
    va_start(args, fmt);
    dev_printk_level(severity ? severity - '0' : LOGLEVEL_DEFAULT, dev, fmt, args);
    va_end(args);
}
EXPORT_SYMBOL(_dev_printk);

#define DEFINE_DEV_PRINTK(fn, severity) \
    void _dev_##fn(const struct device *dev, const char *fmt, ...) \
    { \
        va_list args; \
        va_start(args, fmt); \
        dev_printk_level(severity, dev, fmt, args); \
        va_end(args); \
    } \
    EXPORT_SYMBOL(_dev_##fn)
DEFINE_DEV_PRINTK(emerg, LOGLEVEL_EMERG);
DEFINE_DEV_PRINTK(alert, LOGLEVEL_ALERT);
DEFINE_DEV_PRINTK(crit, LOGLEVEL_CRIT);
DEFINE_DEV_PRINTK(err, LOGLEVEL_ERR);
DEFINE_DEV_PRINTK(warn, LOGLEVEL_WARNING);
DEFINE_DEV_PRINTK(notice, LOGLEVEL_NOTICE);
DEFINE_DEV_PRINTK(info, LOGLEVEL_INFO);

int dev_err_probe(const struct device *dev, int err, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    if (err == -EPROBE_DEFER && dev && dev->p) {
        char *reason = kvasprintf(GFP_KERNEL, fmt, args);
        kfree(dev->p->deferred_probe_reason);
        dev->p->deferred_probe_reason = reason;
        dev_dbg(dev, "deferred probe: %s", reason ? reason : "");
    } else {
        char message[512];
        vscnprintf(message, sizeof(message), fmt, args);
        dev_err(dev, "error %d: %s", err, message);
    }
    va_end(args);
    return err;
}
EXPORT_SYMBOL_GPL(dev_err_probe);

/* Device dependency graph. Probe and unbind hold the device mutex. Never
 * wait for a consumer mutex or a driver callback while holding links_lock. */
static DEFINE_MUTEX(device_links_lock);
static struct workqueue_struct *device_link_wq;

static const char *dev_bus_name(const struct device *dev)
{
    if (dev->bus)
        return dev->bus->name;
    return dev->class ? dev->class->name : "No Bus";
}

static struct device_link *to_devlink(struct device *dev)
{
    return container_of(dev, struct device_link, link_dev);
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    const char *name;
    switch (READ_ONCE(to_devlink(dev)->status)) {
    case DL_STATE_NONE: name = "not tracked"; break;
    case DL_STATE_DORMANT: name = "dormant"; break;
    case DL_STATE_AVAILABLE: name = "available"; break;
    case DL_STATE_CONSUMER_PROBE: name = "consumer probing"; break;
    case DL_STATE_ACTIVE: name = "active"; break;
    case DL_STATE_SUPPLIER_UNBIND: name = "supplier unbinding"; break;
    default: name = "unknown"; break;
    }
    return sysfs_emit(buf, "%s\n", name);
}
static DEVICE_ATTR_RO(status);

static ssize_t auto_remove_on_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    u32 flags = READ_ONCE(to_devlink(dev)->flags);
    return sysfs_emit(buf, "%s\n", flags & DL_FLAG_AUTOREMOVE_SUPPLIER ? "supplier unbind" :
                      flags & DL_FLAG_AUTOREMOVE_CONSUMER ? "consumer unbind" : "never");
}
static DEVICE_ATTR_RO(auto_remove_on);

static ssize_t runtime_pm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%d\n", !!(READ_ONCE(to_devlink(dev)->flags) & DL_FLAG_PM_RUNTIME));
}
static DEVICE_ATTR_RO(runtime_pm);

static ssize_t sync_state_only_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%d\n", !!(READ_ONCE(to_devlink(dev)->flags) & DL_FLAG_SYNC_STATE_ONLY));
}
static DEVICE_ATTR_RO(sync_state_only);

static struct attribute *devlink_attrs[] = {
    &dev_attr_status.attr, &dev_attr_auto_remove_on.attr,
    &dev_attr_runtime_pm.attr, &dev_attr_sync_state_only.attr, NULL,
};
ATTRIBUTE_GROUPS(devlink);

static void device_link_release_work(struct work_struct *work)
{
    struct device_link *link = container_of(work, struct device_link, rm_work);
    put_device(link->consumer);
    put_device(link->supplier);
    kfree(link);
}

static void devlink_dev_release(struct device *dev)
{
    struct device_link *link = to_devlink(dev);
    if (!queue_work(device_link_wq, &link->rm_work))
        device_link_release_work(&link->rm_work);
}

static const struct class devlink_class = {
    .name = "devlink", .dev_groups = devlink_groups, .dev_release = devlink_dev_release,
};

static int __init devlink_class_init(void)
{
    device_link_wq = alloc_workqueue("device_link", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
    if (!device_link_wq)
        return -ENOMEM;
    int ret = class_register(&devlink_class);
    if (ret) {
        destroy_workqueue(device_link_wq);
        device_link_wq = NULL;
    }
    return ret;
}
postcore_initcall(devlink_class_init);

void device_link_wait_removal(void)
{
    if (device_link_wq)
        flush_workqueue(device_link_wq);
}
EXPORT_SYMBOL_GPL(device_link_wait_removal);

static int devlink_symlinks(struct device_link *link, bool add)
{
    struct device *sup = link->supplier, *con = link->consumer;
    struct kobject *node = &link->link_dev.kobj;
    char *cs = kasprintf(GFP_KERNEL, "consumer:%s:%s", dev_bus_name(con), dev_name(con));
    char *ss = kasprintf(GFP_KERNEL, "supplier:%s:%s", dev_bus_name(sup), dev_name(sup));
    int ret = 0;
    if (add) {
        if (!cs || !ss) {
            ret = -ENOMEM;
            goto out;
        }
        ret = sysfs_create_link(node, &sup->kobj, "supplier");
        if (ret)
            goto out;
        ret = sysfs_create_link(node, &con->kobj, "consumer");
        if (ret)
            goto supplier;
        ret = sysfs_create_link(&sup->kobj, node, cs);
        if (ret)
            goto consumer;
        ret = sysfs_create_link(&con->kobj, node, ss);
        if (!ret)
            goto out;
    } else if (ss) {
        sysfs_remove_link(&con->kobj, ss);
    }
    if (cs)
        sysfs_remove_link(&sup->kobj, cs);
consumer:
    sysfs_remove_link(node, "consumer");
supplier:
    sysfs_remove_link(node, "supplier");
out:
    kfree(cs);
    kfree(ss);
    return ret;
}

static enum device_link_state device_link_status(struct device_link *link)
{
    enum dl_dev_state supplier = link->supplier->links.status;
    enum dl_dev_state consumer = link->consumer->links.status;
    if (!(link->flags & DL_FLAG_MANAGED))
        return DL_STATE_NONE;
    if (supplier == DL_DEV_UNBINDING)
        return DL_STATE_SUPPLIER_UNBIND;
    if (consumer == DL_DEV_PROBING && (supplier == DL_DEV_PROBING || supplier == DL_DEV_DRIVER_BOUND))
        return DL_STATE_CONSUMER_PROBE;
    if (supplier != DL_DEV_DRIVER_BOUND)
        return DL_STATE_DORMANT;
    return consumer == DL_DEV_DRIVER_BOUND ? DL_STATE_ACTIVE : DL_STATE_AVAILABLE;
}

/* Walk toward suppliers, including the implicit edges to parents. A device
 * linked through several paths is visited once, without recursion on the kernel stack. */
static bool device_is_dependent(struct device *consumer, struct device *supplier)
{
    LIST_HEAD(todo);
    struct device *dev;
    bool found = false;
    list_add(&supplier->links.defer_sync, &todo);
    list_for_each_entry(dev, &todo, links.defer_sync) {
        if (dev == consumer) {
            found = true;
            break;
        }
        struct device_link *link;
        list_for_each_entry(link, &dev->links.suppliers, c_node) {
            if (!(link->flags & DL_FLAG_SYNC_STATE_ONLY) && list_empty(&link->supplier->links.defer_sync))
                list_add_tail(&link->supplier->links.defer_sync, &todo);
        }
        if (dev->parent && list_empty(&dev->parent->links.defer_sync))
            list_add_tail(&dev->parent->links.defer_sync, &todo);
    }
    while (!list_empty(&todo))
        list_del_init(todo.next);
    return found;
}

#define DL_MANAGED_LINK_FLAGS (DL_FLAG_AUTOREMOVE_CONSUMER | DL_FLAG_AUTOREMOVE_SUPPLIER | \
                               DL_FLAG_AUTOPROBE_CONSUMER | DL_FLAG_SYNC_STATE_ONLY | \
                               DL_FLAG_INFERRED | DL_FLAG_CYCLE)
#define DL_ADD_VALID_FLAGS (DL_MANAGED_LINK_FLAGS | DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME | \
                            DL_FLAG_RPM_ACTIVE)

static void merge_device_link(struct device_link *link, u32 flags)
{
    u32 old = link->flags;
    if (flags & DL_FLAG_STATELESS) {
        kref_get(&link->kref);
        link->flags |= DL_FLAG_STATELESS;
    } else {
        if (!(old & DL_FLAG_MANAGED)) {
            kref_get(&link->kref);
            link->flags |= flags;
        }
        if (!(flags & DL_FLAG_INFERRED))
            link->flags &= ~DL_FLAG_INFERRED;
        if (!(flags & DL_FLAG_SYNC_STATE_ONLY))
            link->flags &= ~DL_FLAG_SYNC_STATE_ONLY;
        if (!(flags & DL_FLAG_AUTOREMOVE_CONSUMER)) {
            if ((old & DL_FLAG_AUTOREMOVE_CONSUMER) && (flags & DL_FLAG_AUTOREMOVE_SUPPLIER))
                link->flags |= DL_FLAG_AUTOREMOVE_SUPPLIER;
            link->flags &= ~DL_FLAG_AUTOREMOVE_CONSUMER;
            if (!(flags & DL_FLAG_AUTOREMOVE_SUPPLIER))
                link->flags &= ~DL_FLAG_AUTOREMOVE_SUPPLIER;
        }
        link->flags |= flags & DL_FLAG_AUTOPROBE_CONSUMER;
    }
    link->flags |= flags & DL_FLAG_PM_RUNTIME;
    link->status = device_link_status(link);
}

struct device_link *device_link_add(struct device *consumer, struct device *supplier, u32 flags)
{
    if (!consumer || !supplier || consumer == supplier || !device_link_wq ||
        (flags & ~DL_ADD_VALID_FLAGS) ||
        ((flags & DL_FLAG_STATELESS) && (flags & DL_MANAGED_LINK_FLAGS)) ||
        ((flags & DL_FLAG_AUTOPROBE_CONSUMER) &&
         (flags & (DL_FLAG_AUTOREMOVE_CONSUMER | DL_FLAG_AUTOREMOVE_SUPPLIER))) ||
        ((flags & DL_FLAG_SYNC_STATE_ONLY) &&
         (flags & ~(DL_FLAG_SYNC_STATE_ONLY | DL_FLAG_INFERRED | DL_FLAG_CYCLE))))
        return NULL;
    bool active = (flags & DL_FLAG_PM_RUNTIME) && (flags & DL_FLAG_RPM_ACTIVE);
    if (active && pm_runtime_resume_and_get(supplier) < 0) return NULL;
    if (!(flags & DL_FLAG_STATELESS))
        flags |= DL_FLAG_MANAGED;
    if (flags & DL_FLAG_AUTOREMOVE_SUPPLIER)
        flags &= ~DL_FLAG_AUTOREMOVE_CONSUMER;

    struct device_link *link;
    mutex_lock(&device_links_lock);
    if (!device_is_registered(supplier) || supplier->p->dead ||
        (consumer->p && consumer->p->dead) ||
        (!(flags & DL_FLAG_SYNC_STATE_ONLY) && device_is_dependent(consumer, supplier)))
        goto reject;
    list_for_each_entry(link, &supplier->links.consumers, s_node) {
        if (link->consumer == consumer) {
            if ((flags & DL_FLAG_PM_RUNTIME) && !(link->flags & DL_FLAG_PM_RUNTIME))
                pm_runtime_new_link(consumer);
            merge_device_link(link, flags);
            goto out;
        }
    }
    link = kzalloc(sizeof(*link), GFP_KERNEL);
    if (!link)
        goto out;
    link->flags = flags;
    link->supplier = get_device(supplier);
    link->consumer = get_device(consumer);
    link->status = device_link_status(link);
    kref_init(&link->kref);
    refcount_set(&link->rpm_active, 1);
    INIT_WORK(&link->rm_work, device_link_release_work);
    device_initialize(&link->link_dev);
    link->link_dev.class = &devlink_class;
    int ret = dev_set_name(&link->link_dev, "%s:%s--%s:%s", dev_bus_name(supplier),
                           dev_name(supplier), dev_bus_name(consumer), dev_name(consumer));
    if (!ret)
        ret = device_add(&link->link_dev);
    if (!ret) {
        ret = devlink_symlinks(link, true);
        if (ret)
            device_del(&link->link_dev);
    }
    if (ret) {
        put_device(&link->link_dev);
        goto reject;
    }
    list_add_tail(&link->s_node, &supplier->links.consumers);
    list_add_tail(&link->c_node, &consumer->links.suppliers);
    if (flags & DL_FLAG_PM_RUNTIME) pm_runtime_new_link(consumer);
out:
    if (active) refcount_inc(&link->rpm_active);
    bool resume = (flags & DL_FLAG_PM_RUNTIME) && !active && link->status == DL_STATE_CONSUMER_PROBE;
    mutex_unlock(&device_links_lock);
    if (resume) pm_runtime_resume(supplier);
    return link;
reject:
    mutex_unlock(&device_links_lock);
    if (active) pm_runtime_put(supplier);
    return NULL;
}
EXPORT_SYMBOL_GPL(device_link_add);

static void device_link_release(struct kref *ref)
{
    struct device_link *link = container_of(ref, struct device_link, kref);
    if (!list_empty(&link->s_node)) {
        pm_runtime_drop_link(link);
        list_del_init(&link->s_node);
        list_del_init(&link->c_node);
        devlink_symlinks(link, false);
        device_del(&link->link_dev);
    }
    put_device(&link->link_dev);
}

static void device_link_drop_managed(struct device_link *link)
{
    link->status = DL_STATE_NONE;
    link->flags &= ~(DL_FLAG_MANAGED | DL_MANAGED_LINK_FLAGS);
    kref_put(&link->kref, device_link_release);
}

static void device_link_put_stateless(struct device_link *link)
{
    if (!(link->flags & DL_FLAG_STATELESS))
        return;
    if ((link->flags & DL_FLAG_MANAGED) && kref_read(&link->kref) == 2)
        link->flags &= ~DL_FLAG_STATELESS;
    kref_put(&link->kref, device_link_release);
}

void device_link_del(struct device_link *link)
{
    mutex_lock(&device_links_lock);
    device_link_put_stateless(link);
    mutex_unlock(&device_links_lock);
}
EXPORT_SYMBOL_GPL(device_link_del);

void device_link_remove(void *consumer, struct device *supplier)
{
    struct device_link *link;
    mutex_lock(&device_links_lock);
    list_for_each_entry(link, &supplier->links.consumers, s_node) {
        if (link->consumer == consumer) {
            device_link_put_stateless(link);
            break;
        }
    }
    mutex_unlock(&device_links_lock);
}
EXPORT_SYMBOL_GPL(device_link_remove);

static bool device_link_managed(struct device_link *link)
{
    return (link->flags & DL_FLAG_MANAGED) && !(link->flags & DL_FLAG_SYNC_STATE_ONLY);
}

int device_links_check_suppliers(struct device *dev)
{
    struct device_link *link;
    int ret = 0;
    mutex_lock(&device_links_lock);
    list_for_each_entry(link, &dev->links.suppliers, c_node) {
        if (device_link_managed(link) && link->status != DL_STATE_AVAILABLE) {
            ret = -EPROBE_DEFER;
            goto out;
        }
    }
    dev->links.status = DL_DEV_PROBING;
    list_for_each_entry(link, &dev->links.suppliers, c_node)
        if (device_link_managed(link))
            link->status = DL_STATE_CONSUMER_PROBE;
out:
    mutex_unlock(&device_links_lock);
    return ret;
}

static void device_sync_state(void *arg, async_cookie_t cookie)
{
    (void)cookie;
    struct device *dev = arg;
    struct device_link *link;
    bool sync = false;
    device_lock(dev);
    mutex_lock(&device_links_lock);
    if (!dev->p->dead && dev->links.status == DL_DEV_DRIVER_BOUND && !dev->state_synced) {
        sync = true;
        list_for_each_entry(link, &dev->links.consumers, s_node)
            if (link->flags & DL_FLAG_MANAGED && link->status != DL_STATE_ACTIVE) {
                sync = false;
                break;
            }
        dev->state_synced = sync;
    }
    mutex_unlock(&device_links_lock);
    if (sync) {
        if (dev->bus && dev->bus->sync_state)
            dev->bus->sync_state(dev);
        else if (dev->driver && dev->driver->sync_state)
            dev->driver->sync_state(dev);
    }
    device_unlock(dev);
    put_device(dev);
}

static void device_links_queue_sync_state(struct device *dev)
{
    if (dev->links.status != DL_DEV_DRIVER_BOUND || dev->state_synced ||
        (!(dev->bus && dev->bus->sync_state) && !(dev->driver && dev->driver->sync_state)))
        return;
    get_device(dev);
    if (!async_schedule_dev_nocall(device_sync_state, dev))
        put_device(dev);
}

void device_links_driver_bound(struct device *dev)
{
    struct device_link *link, *next;
    mutex_lock(&device_links_lock);
    dev->links.status = DL_DEV_DRIVER_BOUND;
    list_for_each_entry(link, &dev->links.consumers, s_node) {
        if (!(link->flags & DL_FLAG_MANAGED))
            continue;
        link->status = device_link_status(link);
        if ((link->flags & DL_FLAG_AUTOPROBE_CONSUMER) && link->status == DL_STATE_AVAILABLE &&
            link->consumer->p && device_is_registered(link->consumer))
            driver_deferred_probe_add(link->consumer);
    }
    list_for_each_entry_safe(link, next, &dev->links.suppliers, c_node) {
        if (!(link->flags & DL_FLAG_MANAGED))
            continue;
        struct device *supplier = link->supplier;
        if (link->flags & DL_FLAG_SYNC_STATE_ONLY)
            device_link_drop_managed(link);
        else
            link->status = DL_STATE_ACTIVE;
        device_links_queue_sync_state(supplier);
    }
    device_links_queue_sync_state(dev);
    mutex_unlock(&device_links_lock);
}

static bool device_link_busy(struct device_link *link)
{
    return device_link_managed(link) &&
           (link->status == DL_STATE_ACTIVE || link->status == DL_STATE_CONSUMER_PROBE);
}

bool device_links_busy(struct device *dev)
{
    struct device_link *link;
    bool busy = false;
    mutex_lock(&device_links_lock);
    list_for_each_entry(link, &dev->links.consumers, s_node) {
        if (device_link_busy(link))
            busy = true;
        else if (device_link_managed(link))
            link->status = DL_STATE_SUPPLIER_UNBIND;
    }
    dev->links.status = DL_DEV_UNBINDING;
    mutex_unlock(&device_links_lock);
    return busy;
}

void device_links_unbind_consumers(struct device *dev)
{
    struct device_link *link;
    for (;;) {
        struct device *consumer = NULL;
        mutex_lock(&device_links_lock);
        dev->links.status = DL_DEV_UNBINDING;
        list_for_each_entry(link, &dev->links.consumers, s_node)
            if (device_link_busy(link)) {
                consumer = get_device(link->consumer);
                break;
            }
        mutex_unlock(&device_links_lock);
        if (!consumer)
            break;
        device_release_driver(consumer);
        put_device(consumer);
    }
}

void device_links_driver_cleanup(struct device *dev)
{
    struct device_link *link, *next;
    mutex_lock(&device_links_lock);
    dev->links.status = DL_DEV_NO_DRIVER;
    dev->state_synced = false;
    list_for_each_entry_safe(link, next, &dev->links.suppliers, c_node) {
        if (!(link->flags & DL_FLAG_MANAGED))
            continue;
        if (link->flags & DL_FLAG_AUTOREMOVE_CONSUMER)
            device_link_drop_managed(link);
        else
            link->status = device_link_status(link);
    }
    list_for_each_entry_safe(link, next, &dev->links.consumers, s_node) {
        if (!(link->flags & DL_FLAG_MANAGED))
            continue;
        if (link->flags & DL_FLAG_AUTOREMOVE_SUPPLIER)
            device_link_drop_managed(link);
        else
            link->status = DL_STATE_DORMANT;
    }
    mutex_unlock(&device_links_lock);
}

static void device_link_purge(struct device_link *link)
{
    /* Stateless references may outlive the sysfs nodes. Retain the object
     * and endpoint references until the last device_link_del(). */
    pm_runtime_drop_link(link);
    list_del_init(&link->s_node);
    list_del_init(&link->c_node);
    devlink_symlinks(link, false);
    device_del(&link->link_dev);
    if (link->flags & DL_FLAG_MANAGED)
        device_link_drop_managed(link);
}

void device_links_purge(struct device *dev)
{
    if (dev->class == &devlink_class)
        return;
    struct device_link *link, *next;
    mutex_lock(&device_links_lock);
    list_for_each_entry_safe(link, next, &dev->links.suppliers, c_node)
        device_link_purge(link);
    list_for_each_entry_safe(link, next, &dev->links.consumers, s_node)
        device_link_purge(link);
    mutex_unlock(&device_links_lock);
}

/* Power callbacks may in turn bind devices or add new links. Keep the links
 * alive during the callback without holding the device graph mutex. */
static int device_links_get_suppliers(struct device *dev, bool probe)
{
    if (!READ_ONCE(dev->power.links_count)) return 0;
    mutex_lock(&device_links_lock);
    unsigned int n = dev->power.links_count;
    struct device_link **links = kcalloc(n, sizeof(*links), GFP_KERNEL);
    if (!links) {
        mutex_unlock(&device_links_lock);
        return -ENOMEM;
    }
    struct device_link *link;
    unsigned int count = 0;
    list_for_each_entry(link, &dev->links.suppliers, c_node) {
        if (!(link->flags & DL_FLAG_PM_RUNTIME)) continue;
        if (count == n) break;
        get_device(&link->link_dev);
        links[count++] = link;
    }
    mutex_unlock(&device_links_lock);
    int ret = 0;
    for (unsigned int i = 0; i < count; ++i) {
        link = links[i];
        if (!ret) {
            int status = pm_runtime_get_sync(link->supplier);
            bool keep = probe || status >= 0 || status == -EACCES;
            if (!keep) ret = status;
            mutex_lock(&device_links_lock);
            if (list_empty(&link->c_node)) keep = false;
            if (keep) {
                if (probe) link->supplier_preactivated = true;
                else refcount_inc(&link->rpm_active);
            }
            mutex_unlock(&device_links_lock);
            if (!keep) pm_runtime_put(link->supplier);
        }
        put_device(&link->link_dev);
    }
    kfree(links);
    if (ret) rpm_put_suppliers(dev);
    return ret;
}

void pm_runtime_get_suppliers(struct device *dev)
{
    device_links_get_suppliers(dev, true);
}

void pm_runtime_put_suppliers(struct device *dev)
{
    if (!READ_ONCE(dev->power.links_count)) return;
    mutex_lock(&device_links_lock);
    struct device_link *link;
    list_for_each_entry(link, &dev->links.suppliers, c_node) {
        if (!link->supplier_preactivated) continue;
        link->supplier_preactivated = false;
        pm_runtime_put(link->supplier);
    }
    mutex_unlock(&device_links_lock);
}

int rpm_get_suppliers(struct device *dev)
{
    return device_links_get_suppliers(dev, false);
}

void pm_runtime_release_supplier(struct device_link *link)
{
    while (refcount_read(&link->rpm_active) > 1 &&
           refcount_read(&link->rpm_active) != (unsigned int)REFCOUNT_SATURATED) {
        refcount_dec(&link->rpm_active);
        pm_runtime_put_noidle(link->supplier);
    }
}

void rpm_put_suppliers(struct device *dev)
{
    if (!READ_ONCE(dev->power.links_count)) return;
    mutex_lock(&device_links_lock);
    struct device_link *link;
    list_for_each_entry(link, &dev->links.suppliers, c_node) {
        if (!(link->flags & DL_FLAG_PM_RUNTIME)) continue;
        pm_runtime_release_supplier(link);
        pm_request_idle(link->supplier);
    }
    mutex_unlock(&device_links_lock);
}

void pm_runtime_new_link(struct device *dev)
{
    WRITE_ONCE(dev->power.links_count, dev->power.links_count + 1);
}

void pm_runtime_drop_link(struct device_link *link)
{
    if (!(link->flags & DL_FLAG_PM_RUNTIME)) return;
    struct device *dev = link->consumer;
    WRITE_ONCE(dev->power.links_count, dev->power.links_count - 1);
    if (link->supplier_preactivated) {
        link->supplier_preactivated = false;
        pm_runtime_put_noidle(link->supplier);
    }
    pm_runtime_release_supplier(link);
    pm_request_idle(link->supplier);
}

/** @copydoc device_shutdown */
void device_shutdown(void)
{
    wait_for_device_probe();
    device_block_probing();
    if (!devices_kset) return;
    for (;;) {
        unsigned long flags;
        spin_lock_irqsave(&devices_kset->list_lock, flags);
        if (list_empty(&devices_kset->list)) {
            spin_unlock_irqrestore(&devices_kset->list_lock, flags);
            break;
        }
        struct kobject *obj = list_last_entry(&devices_kset->list, struct kobject, entry);
        struct device *dev = get_device(kobj_to_dev(obj));
        struct device *parent = get_device(dev->parent);
        list_del_init(&obj->entry);
        spin_unlock_irqrestore(&devices_kset->list_lock, flags);

        if (parent) device_lock(parent);
        device_lock(dev);
        pm_runtime_get_noresume(dev);
        pm_runtime_barrier(dev);
        if (dev->class && dev->class->shutdown_pre) dev->class->shutdown_pre(dev);
        if (dev->bus && dev->bus->shutdown) dev->bus->shutdown(dev);
        else if (dev->driver && dev->driver->shutdown) dev->driver->shutdown(dev);
        device_unlock(dev);
        if (parent) device_unlock(parent);
        put_device(dev);
        put_device(parent);
    }
}
