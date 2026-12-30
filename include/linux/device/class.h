/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DEVICE_CLASS_H_
#define _DEVICE_CLASS_H_
#include <linux/types.h>
#include <linux/sysfs.h>
#include <linux/list.h>
#include <linux/klist.h>
#include <linux/device/bus.h>

struct device;
struct device_type;
struct class;
struct class_dev_iter {
    struct klist_iter ki;
    const struct device_type *type;
    struct subsys_private *sp;
};
void class_dev_iter_init(struct class_dev_iter *iter, const struct class *cls,
                         const struct device *start, const struct device_type *type);
struct device *class_dev_iter_next(struct class_dev_iter *iter);
void class_dev_iter_exit(struct class_dev_iter *iter);
struct attribute_group;
struct kobj_uevent_env;
struct kobj_ns_type_operations;
struct dev_pm_ops;
struct class {
    const char *name;
    const struct attribute_group **class_groups, **dev_groups;
    int (*dev_uevent)(const struct device *, struct kobj_uevent_env *);
    char *(*devnode)(const struct device *, umode_t *);
    void (*class_release)(const struct class *);
    void (*dev_release)(struct device *);
    int (*shutdown_pre)(struct device *);
    const struct kobj_ns_type_operations *ns_type;
    const void *(*namespace)(const struct device *);
    const struct dev_pm_ops *pm;
};

struct class_interface {
    struct list_head node;
    const struct class *class;
    int (*add_dev)(struct device *dev);
    void (*remove_dev)(struct device *dev);
};

struct class_attribute {
    struct attribute attr;
    ssize_t (*show)(const struct class *, const struct class_attribute *, char *);
    ssize_t (*store)(const struct class *, const struct class_attribute *, const char *, size_t);
};

#define CLASS_ATTR_RO(_name) \
    struct class_attribute class_attr_##_name = __ATTR_RO(_name)
#define CLASS_ATTR_WO(_name) \
    struct class_attribute class_attr_##_name = __ATTR_WO(_name)
#define CLASS_ATTR_RW(_name) \
    struct class_attribute class_attr_##_name = __ATTR_RW(_name)

int class_create_file_ns(const struct class *cls, const struct class_attribute *attr, const void *ns);
static inline int class_create_file(const struct class *cls, const struct class_attribute *attr)
{
    return class_create_file_ns(cls, attr, NULL);
}
void class_remove_file_ns(const struct class *cls, const struct class_attribute *attr, const void *ns);
static inline void class_remove_file(const struct class *cls, const struct class_attribute *attr)
{
    class_remove_file_ns(cls, attr, NULL);
}

int class_interface_register(struct class_interface *intf);
void class_interface_unregister(struct class_interface *intf);
int class_register(const struct class *cls);
void class_unregister(const struct class *cls);
struct class *class_create(const char *name);
void class_destroy(const struct class *cls);
struct device *class_find_device(const struct class *cls, const struct device *start,
                                 const void *data, int (*match)(struct device *, const void *));
int class_for_each_device(const struct class *cls, const struct device *start,
                          void *data, int (*fn)(struct device *, void *));
static inline struct device *class_find_device_by_devt(const struct class *cls, dev_t devt)
{
    return class_find_device(cls, NULL, &devt, device_match_devt);
}
static inline struct device *class_find_device_by_name(const struct class *cls, const char *name)
{
    return class_find_device(cls, NULL, name, device_match_name);
}
#endif
