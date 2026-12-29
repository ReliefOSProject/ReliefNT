/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/device.h>
#include <linux/errno.h>
#include <reliefnt/export.h>
#include <linux/slab.h>

/* Bus registration, bind and unbind are synchronous operations under the
 * kernel execution owner. No registry spinlock spans a driver callback.
 * Device references and managed resource operations may run on other CPUs. */
struct registered_bus {
    const struct bus_type *type;
    struct registered_bus *next;
    struct device_driver *drivers;
};

static struct registered_bus *buses;
static struct device *devices;

static struct registered_bus *find_bus(const struct bus_type *type)
{
    for (struct registered_bus *bus = buses; bus; bus = bus->next)
        if (bus->type == type)
            return bus;
    return NULL;
}

int bus_register(const struct bus_type *type)
{
    if (!type || !type->name || !type->name[0])
        return -EINVAL;
    for (struct registered_bus *b = buses; b; b = b->next)
        if (!__builtin_strcmp(type->name, b->type->name))
            return -EEXIST;
    struct registered_bus *bus = kzalloc(sizeof(*bus), GFP_KERNEL);
    if (!bus)
        return -ENOMEM;
    *bus = (struct registered_bus){.next = buses, .type = type};
    buses = bus;
    return 0;
}
EXPORT_SYMBOL(bus_register);

void bus_unregister(const struct bus_type *type)
{
    struct registered_bus **link = &buses;
    while (*link && (*link)->type != type)
        link = &(*link)->next;
    if (!*link || (*link)->drivers)
        return;
    for (struct device *dev = devices; dev; dev = dev->next)
        if (dev->bus == type)
            return;
    struct registered_bus *bus = *link;
    *link = bus->next;
    kfree(bus);
}
EXPORT_SYMBOL(bus_unregister);

static void device_release(struct kobject *kobj)
{
    struct device *dev = container_of(kobj, struct device, kobj);
    devres_release_all(dev);
    if (dev->release)
        dev->release(dev);
}

static const struct kobj_type device_ktype = { .release = device_release };

void device_initialize(struct device *dev)
{
    kobject_init(&dev->kobj, &device_ktype);
    dev->kobj.name = dev->init_name;
    dev->kobj.parent = NULL;
    dev->devres_lock = (spinlock_t)__SPIN_LOCK_UNLOCKED(devres_lock);
    dev->devres = NULL;
    dev->next = NULL;
    dev->registered = dev->probing = dev->removing = false;
}
EXPORT_SYMBOL(device_initialize);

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

static int try_bind(struct device *dev, struct device_driver *driver)
{
    const struct bus_type *bus = dev->bus;
    if (!bus || bus != driver->bus || dev->driver || dev->removing)
        return 0;
    int match = bus->match ? bus->match(dev, driver) : 1;
    if (match <= 0)
        return match;
    dev->driver = driver;
    dev->probing = true;
    int ret = bus->probe ? bus->probe(dev) : driver->probe ? driver->probe(dev) : 0;
    if (ret) {
        devres_release_all(dev);
        dev->driver_data = NULL;
        dev->driver = NULL;
    }
    dev->probing = false;
    return ret ? ret : 1;
}

int device_attach(struct device *dev)
{
    if (!dev || !dev->registered || dev->removing)
        return -ENODEV;
    if (dev->driver)
        return dev->probing ? -EBUSY : 1;
    struct registered_bus *bus = find_bus(dev->bus);
    if (!bus)
        return 0;
    for (struct device_driver *driver = bus->drivers; driver; driver = driver->next) {
        int ret = try_bind(dev, driver);
        if (ret && ret != -ENODEV && ret != -ENXIO)
            return ret;
    }
    return 0;
}
EXPORT_SYMBOL(device_attach);

void device_release_driver(struct device *dev)
{
    if (!dev || !dev->driver || dev->probing || dev->removing)
        return;
    dev->removing = true;
    if (dev->bus && dev->bus->remove)
        dev->bus->remove(dev);
    else if (dev->driver->remove)
        (void)dev->driver->remove(dev);
    devres_release_all(dev);
    dev->driver_data = NULL;
    dev->driver = NULL;
    dev->removing = false;
}
EXPORT_SYMBOL(device_release_driver);

int device_add(struct device *dev)
{
    if (!dev || !kref_read(&dev->kobj.kref) || !dev_name(dev) || !dev_name(dev)[0] || dev->parent == dev)
        return -EINVAL;
    if (dev->registered || dev->removing)
        return -EBUSY;
    if (dev->bus && !find_bus(dev->bus))
        return -ENODEV;
    struct device **tail = &devices;
    while (*tail) {
        if (dev->parent == (*tail)->parent && !__builtin_strcmp(dev_name(*tail), dev_name(dev)))
            return -EEXIST;
        tail = &(*tail)->next;
    }
    if (dev->parent && (!dev->parent->registered || !get_device(dev->parent)))
        return -ENODEV;
    dev->kobj.name = dev_name(dev);
    dev->kobj.parent = dev->parent ? &dev->parent->kobj : NULL;
    dev->next = NULL;
    *tail = dev;
    dev->registered = true;
    /* The device remains registered if every matching probe declines it. */
    (void)device_attach(dev);
    return 0;
}
EXPORT_SYMBOL(device_add);

void device_del(struct device *dev)
{
    if (!dev || !dev->registered || dev->probing || dev->removing)
        return;
    struct device **link = &devices;
    while (*link && *link != dev)
        link = &(*link)->next;
    if (!*link)
        return;
    *link = dev->next;
    dev->next = NULL;
    dev->registered = false;
    device_release_driver(dev);
    dev->kobj.parent = NULL;
    put_device(dev->parent);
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
    if (dev && dev->registered && !dev->probing && !dev->removing) {
        device_del(dev);
        put_device(dev);
    }
}
EXPORT_SYMBOL(device_unregister);

int driver_register(struct device_driver *driver)
{
    if (!driver || !driver->name || !driver->name[0])
        return -EINVAL;
    struct registered_bus *bus = find_bus(driver->bus);
    if (!bus)
        return -ENODEV;
    struct device_driver **link = &bus->drivers;
    while (*link) {
        if (!__builtin_strcmp((*link)->name, driver->name))
            return -EBUSY;
        link = &(*link)->next;
    }
    *link = driver;
    driver->next = NULL;
    for (struct device *dev = devices; dev; dev = dev->next)
        (void)try_bind(dev, driver);
    return 0;
}
EXPORT_SYMBOL(driver_register);

void driver_unregister(struct device_driver *driver)
{
    struct registered_bus *bus = driver ? find_bus(driver->bus) : NULL;
    if (!bus)
        return;
    struct device_driver **link = &bus->drivers;
    while (*link && *link != driver)
        link = &(*link)->next;
    if (!*link)
        return;
    *link = driver->next;
    driver->next = NULL;
    for (struct device *dev = devices; dev; dev = dev->next)
        if (dev->driver == driver)
            device_release_driver(dev);
}
EXPORT_SYMBOL(driver_unregister);
