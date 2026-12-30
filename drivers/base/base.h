/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRIVERS_BASE_BASE_H
#define DRIVERS_BASE_BASE_H
#include <linux/device.h>
#include <linux/notifier.h>
void bus_notify(struct device *dev, enum bus_notifier_event event);
struct subsys_private {
    struct kset subsys;
    struct klist klist_devices, klist_drivers;
    struct kset *devices_kset;
    struct kset *drivers_kset;
    const struct bus_type *bus;
    const struct class *class;
    struct list_head interfaces;
    struct blocking_notifier_head bus_notifier;
    bool drivers_autoprobe;
};
struct driver_private {
    struct kobject kobj;
    struct klist klist_devices;
    struct klist_node knode_bus;
    struct device_driver *driver;
};
struct device_private {
    struct klist klist_children;
    struct klist_node knode_parent, knode_driver, knode_bus, knode_class;
    struct list_head deferred_probe;
    const struct device_driver *async_driver;
    char *deferred_probe_reason;
    struct fwnode_handle *swnode;
    struct device *device;
    bool dead;
};
#define to_device_private_parent(n) container_of(n, struct device_private, knode_parent)
#define to_device_private_driver(n) container_of(n, struct device_private, knode_driver)
#define to_device_private_bus(n) container_of(n, struct device_private, knode_bus)
#define to_device_private_class(n) container_of(n, struct device_private, knode_class)
#define to_driver(obj) container_of(obj, struct driver_private, kobj)
struct subsys_private *class_to_subsys(const struct class *cls);
struct subsys_private *bus_to_subsys(const struct bus_type *bus);
int driver_probe_device(const struct device_driver *drv, struct device *dev);
static inline int driver_match_device(const struct device_driver *drv, struct device *dev)
{
    return drv->bus->match ? drv->bus->match(dev, drv) : 1;
}
void device_block_probing(void);
void device_unblock_probing(void);
void driver_deferred_probe_add(struct device *dev);
int device_links_check_suppliers(struct device *dev);
void device_links_driver_bound(struct device *dev);
bool device_links_busy(struct device *dev);
void device_links_unbind_consumers(struct device *dev);
void device_links_driver_cleanup(struct device *dev);
void device_links_purge(struct device *dev);
void driver_deferred_probe_del(struct device *dev);
void software_node_notify(struct device *dev);
void software_node_notify_remove(struct device *dev);
void device_initial_probe(struct device *dev);
void bus_probe_device(struct device *dev);
void driver_detach(struct device_driver *driver);
int device_driver_unbind(struct device *dev, struct device_driver *drv);
bool class_is_registered(const struct class *cls);
void class_interfaces_add_dev(struct device *dev);
void class_interfaces_remove_dev(struct device *dev);
int devtmpfs_create_node(struct device *dev);
int devtmpfs_delete_node(struct device *dev);
#endif
