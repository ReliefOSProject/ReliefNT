/* SPDX-License-Identifier: Apache-2.0 */
#include "base.h"
#include <linux/compiler.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>

static void klist_devices_get(struct klist_node *n)
{
    get_device(to_device_private_bus(n)->device);
}

static void klist_devices_put(struct klist_node *n)
{
    put_device(to_device_private_bus(n)->device);
}

static void klist_drivers_get(struct klist_node *n)
{
    kobject_get(&container_of(n, struct driver_private, knode_bus)->kobj);
}

static void klist_drivers_put(struct klist_node *n)
{
    kobject_put(&container_of(n, struct driver_private, knode_bus)->kobj);
}

static struct kset *bus_kset;

static struct subsys_private *to_subsys(struct kobject *obj)
{
    return container_of(to_kset(obj), struct subsys_private, subsys);
}

static void bus_release(struct kobject *obj)
{
    kfree(to_subsys(obj));
}

static ssize_t bus_attr_show(struct kobject *obj, struct attribute *a, char *buf)
{
    struct bus_attribute *attr = container_of(a, struct bus_attribute, attr);
    const struct bus_type *bus = to_subsys(obj)->bus;
    return attr->show ? attr->show(bus, buf) : -EIO;
}

static ssize_t bus_attr_store(struct kobject *obj, struct attribute *a, const char *buf, size_t count)
{
    struct bus_attribute *attr = container_of(a, struct bus_attribute, attr);
    const struct bus_type *bus = to_subsys(obj)->bus;
    return attr->store ? attr->store(bus, buf, count) : -EIO;
}

static const struct sysfs_ops bus_sysfs_ops = {
    .show = bus_attr_show, .store = bus_attr_store,
};

static const struct kobj_type bus_ktype = {
    .release = bus_release, .sysfs_ops = &bus_sysfs_ops,
};

int bus_create_file(const struct bus_type *bus, struct bus_attribute *attr)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp || !attr) return -EINVAL;
    return sysfs_create_file(&sp->subsys.kobj, &attr->attr);
}
EXPORT_SYMBOL_GPL(bus_create_file);

void bus_remove_file(const struct bus_type *bus, struct bus_attribute *attr)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp || !attr) return;
    sysfs_remove_file(&sp->subsys.kobj, &attr->attr);
}
EXPORT_SYMBOL_GPL(bus_remove_file);


/* Registration and binding are serialized by the device core. The list
 * lock protects membership, and is never held over driver callbacks. */
struct subsys_private *bus_to_subsys(const struct bus_type *bus)
{
    if (!bus || !bus_kset)
        return NULL;
    struct kobject *obj;
    list_for_each_entry(obj, &bus_kset->list, entry) {
        struct subsys_private *sp = to_subsys(obj);
        if (sp->bus == bus)
            return sp;
    }
    return NULL;
}

struct kset *bus_get_kset(const struct bus_type *bus)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    return sp ? &sp->subsys : NULL;
}
EXPORT_SYMBOL_GPL(bus_get_kset);

void bus_probe_device(struct device *dev)
{
    struct subsys_private *sp = bus_to_subsys(dev->bus);
    if (sp && READ_ONCE(sp->drivers_autoprobe)) device_initial_probe(dev);
}

static int bus_rescan_devices_helper(struct device *dev, void *data)
{
    (void)data;
    int rc = dev->driver ? 0 : device_attach(dev);
    return rc < 0 ? rc : 0;
}

int bus_rescan_devices(const struct bus_type *bus)
{
    return bus_for_each_dev(bus, NULL, NULL, bus_rescan_devices_helper);
}
EXPORT_SYMBOL_GPL(bus_rescan_devices);

int device_reprobe(struct device *dev)
{
    device_release_driver(dev);
    return bus_rescan_devices_helper(dev, NULL);
}
EXPORT_SYMBOL_GPL(device_reprobe);

static ssize_t drivers_probe_store(const struct bus_type *bus, const char *buf, size_t count)
{
    struct device *dev = bus_find_device_by_name(bus, NULL, buf);
    if (!dev) return -ENODEV;
    int rc = bus_rescan_devices_helper(dev, NULL);
    put_device(dev);
    return rc ? -EINVAL : (ssize_t)count;
}
static BUS_ATTR_WO(drivers_probe);

static ssize_t drivers_autoprobe_show(const struct bus_type *bus, char *buf)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp) return -ENODEV;
    return sysfs_emit(buf, "%d\n", READ_ONCE(sp->drivers_autoprobe));
}

static ssize_t drivers_autoprobe_store(const struct bus_type *bus, const char *buf, size_t count)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp) return -ENODEV;
    WRITE_ONCE(sp->drivers_autoprobe, buf[0] != '0');
    return count;
}
static BUS_ATTR_RW(drivers_autoprobe);

static ssize_t uevent_store(const struct bus_type *bus, const char *buf, size_t count)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp) return -ENODEV;
    int rc = kobject_synth_uevent(&sp->subsys.kobj, buf, count);
    return rc ? rc : (ssize_t)count;
}
static BUS_ATTR_WO(uevent);

static struct attribute *bus_attrs[] = {
    &bus_attr_uevent.attr, &bus_attr_drivers_probe.attr, &bus_attr_drivers_autoprobe.attr, NULL
};
ATTRIBUTE_GROUPS(bus);

int bus_register(const struct bus_type *bus)
{
    if (!bus || !bus->name || !*bus->name)
        return -EINVAL;
    if (!bus_kset) {
        bus_kset = kset_create_and_add("bus", NULL, NULL);
        if (!bus_kset)
            return -ENOMEM;
    }
    struct subsys_private *sp = kzalloc(sizeof(*sp), GFP_KERNEL);
    if (!sp)
        return -ENOMEM;
    klist_init(&sp->klist_devices, klist_devices_get, klist_devices_put);
    klist_init(&sp->klist_drivers, klist_drivers_get, klist_drivers_put);
    BLOCKING_INIT_NOTIFIER_HEAD(&sp->bus_notifier);
    sp->bus = bus;
    sp->drivers_autoprobe = true;
    sp->subsys.kobj.ktype = &bus_ktype;
    sp->subsys.kobj.kset = bus_kset;
    int ret = kobject_set_name(&sp->subsys.kobj, "%s", bus->name);
    if (ret) {
        kfree(sp);
        return ret;
    }
    ret = kset_register(&sp->subsys);
    if (ret) {
        kset_put(&sp->subsys);
        return ret;
    }
    sp->devices_kset = kset_create_and_add("devices", NULL, &sp->subsys.kobj);
    sp->drivers_kset = kset_create_and_add("drivers", NULL, &sp->subsys.kobj);
    ret = sp->devices_kset && sp->drivers_kset ? 0 : -ENOMEM;
    if (!ret) ret = sysfs_create_groups(&sp->subsys.kobj, bus_groups);
    if (!ret) ret = sysfs_create_groups(&sp->subsys.kobj, bus->bus_groups);
    if (!ret) return 0;
    kset_unregister(sp->drivers_kset);
    kset_unregister(sp->devices_kset);
    kset_unregister(&sp->subsys);
    return ret;
}
EXPORT_SYMBOL_GPL(bus_register);

void bus_unregister(const struct bus_type *bus)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp || !list_empty(&sp->drivers_kset->list))
        return;
    struct device *dev = bus_find_next_device(bus, NULL);
    if (dev) {
        put_device(dev);
        return;
    }
    kset_unregister(sp->drivers_kset);
    kset_unregister(sp->devices_kset);
    kset_unregister(&sp->subsys);
}
EXPORT_SYMBOL_GPL(bus_unregister);

int bus_for_each_drv(const struct bus_type *bus, struct device_driver *start, void *data,
                     int (*fn)(struct device_driver *, void *))
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp || !fn || (start && (start->bus != bus || !start->p)))
        return -EINVAL;
    struct klist_iter iter;
    struct klist_node *node;
    int rc = 0;
    klist_iter_init_node(&sp->klist_drivers, &iter, start ? &start->p->knode_bus : NULL);
    while ((node = klist_next(&iter))) {
        struct driver_private *p = container_of(node, struct driver_private, knode_bus);
        rc = fn(p->driver, data);
        if (rc) break;
    }
    klist_iter_exit(&iter);
    return rc;
}
EXPORT_SYMBOL_GPL(bus_for_each_drv);

struct device_driver *driver_find(const char *name, const struct bus_type *bus)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp || !name)
        return NULL;
    struct kobject *obj = kset_find_obj(sp->drivers_kset, name);
    if (!obj)
        return NULL;
    struct device_driver *drv = container_of(obj, struct driver_private, kobj)->driver;
    kobject_put(obj);
    return drv;
}
EXPORT_SYMBOL_GPL(driver_find);

static struct device *next_device(struct klist_iter *iter)
{
    struct klist_node *n = klist_next(iter);
    return n ? to_device_private_bus(n)->device : NULL;
}

/** @brief Walk a membership list without holding its lock over callbacks. */
int bus_for_each_dev(const struct bus_type *bus, struct device *start,
                        void *data, int (*fn)(struct device *, void *))
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp || !fn) return -EINVAL;
    struct klist_iter iter;
    struct device *dev;
    int rc = 0;
    klist_iter_init_node(&sp->klist_devices, &iter, start ? &start->p->knode_bus : NULL);
    while ((dev = next_device(&iter))) {
        rc = fn(dev, data);
        if (rc) break;
    }
    klist_iter_exit(&iter);
    return rc;
}
EXPORT_SYMBOL_GPL(bus_for_each_dev);

struct device *bus_find_device(const struct bus_type *bus, struct device *start,
                                const void *data, device_match_t match)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    if (!sp || !match) return NULL;
    struct klist_iter iter;
    struct device *dev;
    klist_iter_init_node(&sp->klist_devices, &iter, start ? &start->p->knode_bus : NULL);
    while ((dev = next_device(&iter))) {
        if (match(dev, data)) { get_device(dev); break; }
    }
    klist_iter_exit(&iter);
    return dev;
}
EXPORT_SYMBOL_GPL(bus_find_device);

int bus_register_notifier(const struct bus_type *bus, struct notifier_block *nb)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    return sp ? blocking_notifier_chain_register(&sp->bus_notifier, nb) : -EINVAL;
}
EXPORT_SYMBOL_GPL(bus_register_notifier);

int bus_unregister_notifier(const struct bus_type *bus, struct notifier_block *nb)
{
    struct subsys_private *sp = bus_to_subsys(bus);
    return sp ? blocking_notifier_chain_unregister(&sp->bus_notifier, nb) : -EINVAL;
}
EXPORT_SYMBOL_GPL(bus_unregister_notifier);

void bus_notify(struct device *dev, enum bus_notifier_event event)
{
    struct subsys_private *sp = dev->bus ? bus_to_subsys(dev->bus) : NULL;
    if (sp) blocking_notifier_call_chain(&sp->bus_notifier, event, dev);
}
