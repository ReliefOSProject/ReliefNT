/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DEVICE_DRIVER_H_
#define _DEVICE_DRIVER_H_

#include <linux/device/bus.h>

bool driver_probe_done(void);
void wait_for_device_probe(void);

enum probe_type {
    PROBE_DEFAULT_STRATEGY,
    PROBE_PREFER_ASYNCHRONOUS,
    PROBE_FORCE_SYNCHRONOUS,
};

struct device_driver {
    const char *name;
    const struct bus_type *bus;
    struct module *owner;
    const struct acpi_device_id *acpi_match_table;
    const char *mod_name;
    int (*probe)(struct device *dev);
    int (*remove)(struct device *dev);
    void (*shutdown)(struct device *dev);
    void (*sync_state)(struct device *dev);
    const struct dev_pm_ops *pm;
    const struct attribute_group **groups, **dev_groups;
    bool suppress_bind_attrs;
    enum probe_type probe_type;
    struct driver_private *p;
};

struct device_driver *driver_find(const char *name, const struct bus_type *bus);
struct driver_attribute {
    struct attribute attr;
    ssize_t (*show)(struct device_driver *, char *);
    ssize_t (*store)(struct device_driver *, const char *, size_t);
};

#define DRIVER_ATTR_RO(_name) \
    struct driver_attribute driver_attr_##_name = __ATTR_RO(_name)
#define DRIVER_ATTR_WO(_name) \
    struct driver_attribute driver_attr_##_name = __ATTR_WO(_name)
#define DRIVER_ATTR_RW(_name) \
    struct driver_attribute driver_attr_##_name = __ATTR_RW(_name)

int driver_create_file(const struct device_driver *driver, const struct driver_attribute *attr);
void driver_remove_file(const struct device_driver *driver, const struct driver_attribute *attr);

int driver_for_each_device(struct device_driver *drv, struct device *start,
                           void *data, int (*fn)(struct device *, void *));
struct device *driver_find_device(const struct device_driver *drv, struct device *start,
                                  const void *data, device_match_t match);
static inline struct device *driver_find_device_by_name(const struct device_driver *drv,
                                                        const char *name)
{
    return driver_find_device(drv, NULL, name, device_match_name);
}
static inline struct device *driver_find_device_by_devt(const struct device_driver *drv, dev_t devt)
{
    return driver_find_device(drv, NULL, &devt, device_match_devt);
}
static inline struct device *driver_find_next_device(const struct device_driver *drv, struct device *cur)
{
    return driver_find_device(drv, cur, NULL, device_match_any);
}
int driver_set_override(struct device *dev, const char **override, const char *s, size_t len);

int driver_register(struct device_driver *driver);
void driver_unregister(struct device_driver *driver);
void device_release_driver(struct device *dev);
int device_attach(struct device *dev);
/* Emit the init and exit records once, using the same registration and
 * unwind paths for built-in and loadable drivers. */
#define module_driver(drv, reg, unreg, ...) \
    static int drv##_init(void) { return reg(&(drv), ##__VA_ARGS__); } \
    module_init(drv##_init); \
    static void drv##_exit(void) { unreg(&(drv), ##__VA_ARGS__); } \
    module_exit(drv##_exit)
#endif
