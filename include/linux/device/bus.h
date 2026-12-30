/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DEVICE_BUS_H_
#define _DEVICE_BUS_H_
#include <linux/types.h>
#include <linux/sysfs.h>
struct device;
typedef int (*device_match_t)(struct device *, const void *);
struct kobj_uevent_env;
struct device_driver;
struct notifier_block;
struct bus_type;

enum bus_notifier_event {
    BUS_NOTIFY_ADD_DEVICE,
    BUS_NOTIFY_DEL_DEVICE,
    BUS_NOTIFY_REMOVED_DEVICE,
    BUS_NOTIFY_BIND_DRIVER,
    BUS_NOTIFY_BOUND_DRIVER,
    BUS_NOTIFY_UNBIND_DRIVER,
    BUS_NOTIFY_UNBOUND_DRIVER,
    BUS_NOTIFY_DRIVER_NOT_BOUND,
};

int bus_register_notifier(const struct bus_type *bus, struct notifier_block *nb);
int bus_unregister_notifier(const struct bus_type *bus, struct notifier_block *nb);

struct bus_type {
    const char *name;
    const char *dev_name;
    const struct attribute_group **bus_groups, **dev_groups, **drv_groups;
    int (*match)(struct device *dev, const struct device_driver *drv);
    int (*uevent)(const struct device *dev, struct kobj_uevent_env *env);
    int (*probe)(struct device *dev);
    void (*remove)(struct device *dev);
    void (*shutdown)(struct device *dev);
    void (*sync_state)(struct device *dev);
    const struct dev_pm_ops *pm;
};

struct bus_attribute {
    struct attribute attr;
    ssize_t (*show)(const struct bus_type *, char *);
    ssize_t (*store)(const struct bus_type *, const char *, size_t);
};

#define BUS_ATTR_RO(_name) \
    struct bus_attribute bus_attr_##_name = __ATTR_RO(_name)
#define BUS_ATTR_WO(_name) \
    struct bus_attribute bus_attr_##_name = __ATTR_WO(_name)
#define BUS_ATTR_RW(_name) \
    struct bus_attribute bus_attr_##_name = __ATTR_RW(_name)

int bus_create_file(const struct bus_type *bus, struct bus_attribute *attr);
void bus_remove_file(const struct bus_type *bus, struct bus_attribute *attr);

int bus_rescan_devices(const struct bus_type *bus);
int device_reprobe(struct device *dev);

int bus_register(const struct bus_type *bus);
void bus_unregister(const struct bus_type *bus);
struct kset *bus_get_kset(const struct bus_type *bus);
int bus_for_each_dev(const struct bus_type *bus, struct device *start, void *data,
                     int (*fn)(struct device *, void *));
int bus_for_each_drv(const struct bus_type *bus, struct device_driver *start, void *data,
                     int (*fn)(struct device_driver *, void *));
/** @brief Return a matching device with one reference for the caller. */
struct device *bus_find_device(const struct bus_type *bus, struct device *start,
                               const void *data, device_match_t match);
int device_match_name(struct device *dev, const void *data);
int device_match_devt(struct device *dev, const void *data);
int device_match_any(struct device *dev, const void *data);
static inline struct device *bus_find_device_by_name(const struct bus_type *bus,
                                                      struct device *start, const char *name)
{
    return bus_find_device(bus, start, name, device_match_name);
}
static inline struct device *bus_find_device_by_devt(const struct bus_type *bus, dev_t devt)
{
    return bus_find_device(bus, NULL, &devt, device_match_devt);
}
static inline struct device *bus_find_next_device(const struct bus_type *bus, struct device *cur)
{
    return bus_find_device(bus, cur, NULL, device_match_any);
}
#endif
