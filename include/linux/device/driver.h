/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DEVICE_DRIVER_H
#define RELIEFNT_LINUX_DEVICE_DRIVER_H
#include <linux/device/bus.h>

struct device_driver {
    const char *name;
    const struct bus_type *bus;
    struct module *owner;
    const char *mod_name;
    int (*probe)(struct device *dev);
    int (*remove)(struct device *dev);
    void (*shutdown)(struct device *dev);
    struct device_driver *next;
};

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
