/* SPDX-License-Identifier: Apache-2.0 */
#include "base.h"
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/string.h>

static void klist_devices_get(struct klist_node *n)
{
    get_device(to_device_private_class(n)->device);
}

static void klist_devices_put(struct klist_node *n)
{
    put_device(to_device_private_class(n)->device);
}

static struct kset *class_kset;

static struct subsys_private *to_class_subsys(struct kobject *obj)
{
    return container_of(to_kset(obj), struct subsys_private, subsys);
}

struct subsys_private *class_to_subsys(const struct class *cls)
{
    if (!cls || !class_kset)
        return NULL;
    struct kobject *obj;
    list_for_each_entry(obj, &class_kset->list, entry) {
        struct subsys_private *p = to_class_subsys(obj);
        if (p->class == cls)
            return p;
    }
    return NULL;
}

static void class_release(struct kobject *obj)
{
    struct subsys_private *p = to_class_subsys(obj);
    if (p->class && p->class->class_release)
        p->class->class_release(p->class);
    kfree(p);
}

static ssize_t class_attr_show(struct kobject *obj, struct attribute *a, char *buf)
{
    struct class_attribute *attr = container_of(a, struct class_attribute, attr);
    const struct class *cls = to_class_subsys(obj)->class;
    return attr->show ? attr->show(cls, attr, buf) : -EIO;
}

static ssize_t class_attr_store(struct kobject *obj, struct attribute *a, const char *buf, size_t count)
{
    struct class_attribute *attr = container_of(a, struct class_attribute, attr);
    const struct class *cls = to_class_subsys(obj)->class;
    return attr->store ? attr->store(cls, attr, buf, count) : -EIO;
}

static const struct sysfs_ops class_sysfs_ops = {
    .show = class_attr_show, .store = class_attr_store,
};

static const struct kobj_type class_ktype = {
    .release = class_release, .sysfs_ops = &class_sysfs_ops,
};

int class_create_file_ns(const struct class *cls, const struct class_attribute *attr, const void *ns)
{
    struct subsys_private *sp = class_to_subsys(cls);
    if (!sp || !attr) return -EINVAL;
    return sysfs_create_file_ns(&sp->subsys.kobj, &attr->attr, ns);
}
EXPORT_SYMBOL_GPL(class_create_file_ns);

void class_remove_file_ns(const struct class *cls, const struct class_attribute *attr, const void *ns)
{
    struct subsys_private *sp = class_to_subsys(cls);
    if (!sp || !attr) return;
    sysfs_remove_file_ns(&sp->subsys.kobj, &attr->attr, ns);
}
EXPORT_SYMBOL_GPL(class_remove_file_ns);


bool class_is_registered(const struct class *cls)
{
    return class_to_subsys(cls) != NULL;
}

/** @brief Publish a class with a unique name. The class may be static and const. */
int class_register(const struct class *cls)
{
    if (!cls || !cls->name || !*cls->name) return -EINVAL;
    if (!class_kset) {
        class_kset = kset_create_and_add("class", NULL, NULL);
        if (!class_kset)
            return -ENOMEM;
    }
    struct subsys_private *p = kzalloc(sizeof(*p), GFP_KERNEL);
    if (!p)
        return -ENOMEM;
    INIT_LIST_HEAD(&p->interfaces);
    klist_init(&p->klist_devices, klist_devices_get, klist_devices_put);
    p->subsys.kobj.ktype = &class_ktype;
    p->subsys.kobj.kset = class_kset;
    int ret = kobject_set_name(&p->subsys.kobj, "%s", cls->name);
    if (ret) {
        kfree(p);
        return ret;
    }
    p->class = cls;
    ret = kset_register(&p->subsys);
    if (ret) {
        p->class = NULL;
        kset_put(&p->subsys);
        return ret;
    }
    ret = sysfs_create_groups(&p->subsys.kobj, cls->class_groups);
    if (ret) {
        p->class = NULL;
        kset_unregister(&p->subsys);
    }
    return ret;
}
EXPORT_SYMBOL_GPL(class_register);

/** @brief Withdraw a class after unregistering all of its devices. */
void class_unregister(const struct class *cls)
{
    struct subsys_private *p = class_to_subsys(cls);
    if (p)
        kset_unregister(&p->subsys);
}
EXPORT_SYMBOL_GPL(class_unregister);

static void class_create_release(const struct class *cls) { kfree(cls); }

/** @brief Allocate and register a class, returning an error pointer on failure. */
struct class *class_create(const char *name)
{
    struct class *cls = kzalloc(sizeof(*cls), GFP_KERNEL);
    if (!cls) return ERR_PTR(-ENOMEM);
    cls->name = name;
    cls->class_release = class_create_release;
    int ret = class_register(cls);
    if (ret) {
        kfree(cls);
        return ERR_PTR(ret);
    }
    return cls;
}
EXPORT_SYMBOL_GPL(class_create);

void class_destroy(const struct class *cls)
{
    if (!IS_ERR_OR_NULL(cls)) class_unregister(cls);
}
EXPORT_SYMBOL_GPL(class_destroy);

static int class_interface_add(struct device *dev, void *data)
{
    struct class_interface *intf = data;
    intf->add_dev(dev);
    return 0;
}

static int class_interface_remove(struct device *dev, void *data)
{
    struct class_interface *intf = data;
    intf->remove_dev(dev);
    return 0;
}

/** @brief Observe existing class members followed by subsequent additions and removals. */
int class_interface_register(struct class_interface *intf)
{
    if (!intf || !intf->class) return -ENODEV;
    struct subsys_private *p = class_to_subsys(intf->class);
    if (!p) return -EINVAL;
    list_add_tail(&intf->node, &p->interfaces);
    if (intf->add_dev) class_for_each_device(intf->class, NULL, intf, class_interface_add);
    return 0;
}
EXPORT_SYMBOL_GPL(class_interface_register);

void class_interface_unregister(struct class_interface *intf)
{
    if (!intf || !class_is_registered(intf->class)) return;
    list_del_init(&intf->node);
    if (intf->remove_dev) class_for_each_device(intf->class, NULL, intf, class_interface_remove);
}
EXPORT_SYMBOL_GPL(class_interface_unregister);

void class_interfaces_add_dev(struct device *dev)
{
    struct subsys_private *p = class_to_subsys(dev->class);
    struct class_interface *intf;
    if (p) list_for_each_entry(intf, &p->interfaces, node)
        if (intf->add_dev) intf->add_dev(dev);
}

void class_interfaces_remove_dev(struct device *dev)
{
    struct subsys_private *p = class_to_subsys(dev->class);
    struct class_interface *intf;
    if (p) list_for_each_entry(intf, &p->interfaces, node)
        if (intf->remove_dev) intf->remove_dev(dev);
}

void class_dev_iter_init(struct class_dev_iter *iter, const struct class *cls,
                         const struct device *start, const struct device_type *type)
{
    struct subsys_private *sp = class_to_subsys(cls);
    iter->sp = sp;
    iter->type = type;
    if (!sp) return;
    kset_get(&sp->subsys);
    klist_iter_init_node(&sp->klist_devices, &iter->ki,
                         start ? &start->p->knode_class : NULL);
}
EXPORT_SYMBOL_GPL(class_dev_iter_init);

struct device *class_dev_iter_next(struct class_dev_iter *iter)
{
    if (!iter->sp) return NULL;
    struct klist_node *n;
    while ((n = klist_next(&iter->ki))) {
        struct device *dev = to_device_private_class(n)->device;
        if (!iter->type || dev->type == iter->type) return dev;
    }
    return NULL;
}
EXPORT_SYMBOL_GPL(class_dev_iter_next);

void class_dev_iter_exit(struct class_dev_iter *iter)
{
    if (!iter->sp) return;
    klist_iter_exit(&iter->ki);
    kset_put(&iter->sp->subsys);
    iter->sp = NULL;
}
EXPORT_SYMBOL_GPL(class_dev_iter_exit);

/** @brief Return a referenced device that matches the supplied class predicate. */
struct device *class_find_device(const struct class *cls, const struct device *start,
                                 const void *data, device_match_t match)
{
    if (!match) return NULL;
    struct class_dev_iter iter;
    struct device *dev;
    class_dev_iter_init(&iter, cls, start, NULL);
    while ((dev = class_dev_iter_next(&iter))) {
        if (match(dev, data)) { get_device(dev); break; }
    }
    class_dev_iter_exit(&iter);
    return dev;
}
EXPORT_SYMBOL_GPL(class_find_device);

int class_for_each_device(const struct class *cls, const struct device *start,
                          void *data, int (*fn)(struct device *, void *))
{
    if (!fn) return -EINVAL;
    struct class_dev_iter iter;
    struct device *dev;
    int rc = 0;
    class_dev_iter_init(&iter, cls, start, NULL);
    if (!iter.sp) return -EINVAL;
    while ((dev = class_dev_iter_next(&iter))) {
        rc = fn(dev, data);
        if (rc) break;
    }
    class_dev_iter_exit(&iter);
    return rc;
}
EXPORT_SYMBOL_GPL(class_for_each_device);
