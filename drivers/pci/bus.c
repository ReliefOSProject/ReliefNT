/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/export.h>

void pci_add_resource_offset(struct list_head *resources, struct resource *res, resource_size_t offset)
{
    struct resource_entry *e = resource_list_create_entry(res, 0);
    if (e) {
        e->offset = offset;
        resource_list_add_tail(e, resources);
    }
}
EXPORT_SYMBOL(pci_add_resource_offset);

void pci_add_resource(struct list_head *resources, struct resource *res)
{
    pci_add_resource_offset(resources, res, 0);
}
EXPORT_SYMBOL(pci_add_resource);

void pci_free_resource_list(struct list_head *resources)
{
    resource_list_free(resources);
}
EXPORT_SYMBOL(pci_free_resource_list);

void pci_bus_add_resource(struct pci_bus *bus, struct resource *res, unsigned int flags)
{
    struct pci_bus_resource *e = kzalloc(sizeof(*e), GFP_KERNEL);
    if (!e) return;
    e->res = res;
    e->flags = flags;
    list_add_tail(&e->list, &bus->resources);
}

struct resource *pci_bus_resource_n(const struct pci_bus *bus, int n)
{
    if (n < 0) return NULL;
    if (n < PCI_BRIDGE_RESOURCE_NUM) return bus->resource[n];
    n -= PCI_BRIDGE_RESOURCE_NUM;
    struct pci_bus_resource *e;
    list_for_each_entry(e, &bus->resources, list)
        if (!n--) return e->res;
    return NULL;
}
EXPORT_SYMBOL_GPL(pci_bus_resource_n);

void pci_bus_remove_resources(struct pci_bus *bus)
{
    for (int i = 0; i < PCI_BRIDGE_RESOURCE_NUM; ++i) bus->resource[i] = NULL;
    struct pci_bus_resource *e, *tmp;
    list_for_each_entry_safe(e, tmp, &bus->resources, list) {
        list_del(&e->list);
        kfree(e);
    }
}

void pci_bus_add_device(struct pci_dev *dev)
{
    if (dev->is_added) return;
    pci_bridge_d3_update(dev);
    dev->match_driver = true;
    (void)device_attach(&dev->dev);
    dev->is_added = true;
}
EXPORT_SYMBOL_GPL(pci_bus_add_device);

/** @brief Make the upstream bus visible to drivers before its secondary buses. */
void pci_bus_add_devices(struct pci_bus *bus)
{
    struct pci_dev *dev;
    list_for_each_entry(dev, &bus->devices, bus_list)
        if (!dev->is_added) pci_bus_add_device(dev);
    list_for_each_entry(dev, &bus->devices, bus_list)
        if (dev->subordinate) pci_bus_add_devices(dev->subordinate);
    bus->is_added = true;
}
EXPORT_SYMBOL(pci_bus_add_devices);

/* Follow the bridge back pointers on ascent. A callback can stop the entire
 * traversal, including all unvisited siblings on parent buses. */
void pci_walk_bus_locked(struct pci_bus *top, int (*cb)(struct pci_dev *, void *), void *data)
{
    struct pci_bus *bus = top;
    struct list_head *pos = bus->devices.next;
    for (;;) {
        if (pos == &bus->devices) {
            if (bus == top) break;
            pos = bus->self->bus_list.next;
            bus = bus->parent;
            continue;
        }
        struct pci_dev *dev = list_entry(pos, struct pci_dev, bus_list);
        if (cb(dev, data)) break;
        if (dev->subordinate) {
            bus = dev->subordinate;
            pos = bus->devices.next;
        } else pos = pos->next;
    }
}
EXPORT_SYMBOL_GPL(pci_walk_bus_locked);

void pci_walk_bus(struct pci_bus *top, int (*cb)(struct pci_dev *, void *), void *data)
{
    down_read(&pci_bus_sem);
    pci_walk_bus_locked(top, cb, data);
    up_read(&pci_bus_sem);
}
EXPORT_SYMBOL_GPL(pci_walk_bus);

unsigned char pci_bus_max_busnr(struct pci_bus *bus)
{
    struct pci_bus *child;
    unsigned int max = bus->busn_res.end;
    list_for_each_entry(child, &bus->children, node) {
        unsigned int n = pci_bus_max_busnr(child);
        if (n > max) max = n;
    }
    return max;
}
EXPORT_SYMBOL_GPL(pci_bus_max_busnr);
