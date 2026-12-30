/* SPDX-License-Identifier: Apache-2.0 */
#include "base.h"
#include <linux/compiler.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/mm.h>

static void klist_devices_get(struct klist_node *n)
{
    get_device(to_device_private_driver(n)->device);
}

static void klist_devices_put(struct klist_node *n)
{
    put_device(to_device_private_driver(n)->device);
}

static void driver_release(struct kobject *obj)
{
    kfree(container_of(obj, struct driver_private, kobj));
}

static ssize_t driver_attr_show(struct kobject *obj, struct attribute *a, char *buf)
{
    struct driver_attribute *attr = container_of(a, struct driver_attribute, attr);
    struct device_driver *driver = container_of(obj, struct driver_private, kobj)->driver;
    return attr->show ? attr->show(driver, buf) : -EIO;
}

static ssize_t driver_attr_store(struct kobject *obj, struct attribute *a, const char *buf, size_t count)
{
    struct driver_attribute *attr = container_of(a, struct driver_attribute, attr);
    struct device_driver *driver = container_of(obj, struct driver_private, kobj)->driver;
    return attr->store ? attr->store(driver, buf, count) : -EIO;
}

static const struct sysfs_ops driver_sysfs_ops = {
    .show = driver_attr_show, .store = driver_attr_store,
};

static const struct kobj_type driver_ktype = {
    .release = driver_release, .sysfs_ops = &driver_sysfs_ops,
};

int driver_create_file(const struct device_driver *driver, const struct driver_attribute *attr)
{
    if (!driver || !driver->p || !attr) return -EINVAL;
    return sysfs_create_file(&driver->p->kobj, &attr->attr);
}
EXPORT_SYMBOL_GPL(driver_create_file);

void driver_remove_file(const struct device_driver *driver, const struct driver_attribute *attr)
{
    if (!driver || !driver->p || !attr) return;
    sysfs_remove_file(&driver->p->kobj, &attr->attr);
}
EXPORT_SYMBOL_GPL(driver_remove_file);


static ssize_t bind_store(struct device_driver *drv, const char *buf, size_t count)
{
    struct device *dev = bus_find_device_by_name(drv->bus, NULL, buf);
    if (!dev) return -ENODEV;
    int rc = driver_match_device(drv, dev) > 0 ? device_driver_attach(drv, dev) : -ENODEV;
    put_device(dev);
    return rc ? rc : (ssize_t)count;
}
static DRIVER_ATTR_WO(bind);

static ssize_t unbind_store(struct device_driver *drv, const char *buf, size_t count)
{
    struct device *dev = bus_find_device_by_name(drv->bus, NULL, buf);
    if (!dev) return -ENODEV;
    int rc = device_driver_unbind(dev, drv);
    put_device(dev);
    return rc ? rc : (ssize_t)count;
}
static DRIVER_ATTR_WO(unbind);

static ssize_t uevent_store(struct device_driver *drv, const char *buf, size_t count)
{
    int rc = kobject_synth_uevent(&drv->p->kobj, buf, count);
    return rc ? rc : (ssize_t)count;
}
static DRIVER_ATTR_WO(uevent);

/** @brief Set a newline-terminated driver name or clear it for normal bus matching. */
int driver_set_override(struct device *dev, const char **override, const char *s, size_t len)
{
    if (!dev || !override || !s || len >= PAGE_SIZE - 1) return -EINVAL;
    size_t n = 0;
    while (n < len && s[n] && s[n] != '\n') ++n;
    char *copy = NULL;
    if (n) {
        copy = kmalloc(n + 1, GFP_KERNEL);
        if (!copy) return -ENOMEM;
        memcpy(copy, s, n);
        copy[n] = 0;
    }
    device_lock(dev);
    const char *old = *override;
    *override = copy;
    device_unlock(dev);
    kfree(old);
    return 0;
}
EXPORT_SYMBOL_GPL(driver_set_override);

int driver_register(struct device_driver *drv)
{
    if (!drv || !drv->name || !*drv->name)
        return -EINVAL;
    struct subsys_private *sp = bus_to_subsys(drv->bus);
    if (!sp)
        return -ENODEV;
    if (drv->p || driver_find(drv->name, drv->bus))
        return -EBUSY;
    struct driver_private *p = kzalloc(sizeof(*p), GFP_KERNEL);
    if (!p)
        return -ENOMEM;
    klist_init(&p->klist_devices, klist_devices_get, klist_devices_put);
    p->driver = drv;
    p->kobj.kset = sp->drivers_kset;
    int ret = kobject_init_and_add(&p->kobj, &driver_ktype, NULL, "%s", drv->name);
    if (ret) {
        kobject_put(&p->kobj);
        return ret;
    }
    drv->p = p;
    klist_add_tail(&p->knode_bus, &sp->klist_drivers);
    ret = driver_create_file(drv, &driver_attr_uevent);
    if (!ret) ret = sysfs_create_groups(&p->kobj, drv->bus->drv_groups);
    if (!ret) ret = sysfs_create_groups(&p->kobj, drv->groups);
    if (!ret && !drv->suppress_bind_attrs) ret = driver_create_file(drv, &driver_attr_unbind);
    if (!ret && !drv->suppress_bind_attrs) ret = driver_create_file(drv, &driver_attr_bind);
    if (!ret && READ_ONCE(sp->drivers_autoprobe)) ret = driver_attach(drv);
    if (ret) driver_unregister(drv);
    else kobject_uevent(&p->kobj, KOBJ_ADD);
    return ret;
}
EXPORT_SYMBOL_GPL(driver_register);

void driver_unregister(struct device_driver *drv)
{
    if (!drv || !drv->p)
        return;
    struct driver_private *p = drv->p;
    if (!drv->suppress_bind_attrs) {
        driver_remove_file(drv, &driver_attr_bind);
        driver_remove_file(drv, &driver_attr_unbind);
    }
    klist_remove(&p->knode_bus);
    driver_detach(drv);
    kobject_del(&p->kobj);
    drv->p = NULL;
    kobject_put(&p->kobj);
}
EXPORT_SYMBOL_GPL(driver_unregister);

static struct device *next_device(struct klist_iter *iter)
{
    struct klist_node *n = klist_next(iter);
    return n ? to_device_private_driver(n)->device : NULL;
}

/** @brief Walk a membership list without holding its lock over callbacks. */
int driver_for_each_device(struct device_driver *drv, struct device *start,
                        void *data, int (*fn)(struct device *, void *))
{
    struct driver_private *sp = drv ? drv->p : NULL;
    if (!sp || !fn) return -EINVAL;
    struct klist_iter iter;
    struct device *dev;
    int rc = 0;
    klist_iter_init_node(&sp->klist_devices, &iter, start ? &start->p->knode_driver : NULL);
    while ((dev = next_device(&iter))) {
        rc = fn(dev, data);
        if (rc) break;
    }
    klist_iter_exit(&iter);
    return rc;
}
EXPORT_SYMBOL_GPL(driver_for_each_device);

struct device *driver_find_device(const struct device_driver *drv, struct device *start,
                                const void *data, device_match_t match)
{
    struct driver_private *sp = drv ? drv->p : NULL;
    if (!sp || !match) return NULL;
    struct klist_iter iter;
    struct device *dev;
    klist_iter_init_node(&sp->klist_devices, &iter, start ? &start->p->knode_driver : NULL);
    while ((dev = next_device(&iter))) {
        if (match(dev, data)) { get_device(dev); break; }
    }
    klist_iter_exit(&iter);
    return dev;
}
EXPORT_SYMBOL_GPL(driver_find_device);
