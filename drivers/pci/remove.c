/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/acpi.h>
#include <linux/export.h>

static void pci_stop_bus_device(struct pci_dev *dev)
{
    if (dev->subordinate) {
        struct list_head *head = &dev->subordinate->devices;
        for (struct list_head *p = head->prev; p != head; p = p->prev)
            pci_stop_bus_device(list_entry(p, struct pci_dev, bus_list));
    }
    dev->match_driver = false;
    if (dev->is_added) {
        device_release_driver(&dev->dev);
        dev->is_added = false;
    }
}

void pci_remove_bus(struct pci_bus *bus)
{
    down_write(&pci_bus_sem);
    list_del_init(&bus->node);
    if (bus->self) bus->self->subordinate = NULL;
    else pci_find_host_bridge(bus)->bus = NULL;
    up_write(&pci_bus_sem);
    acpi_pci_remove_bus(bus);
    if (bus->ops->remove_bus) bus->ops->remove_bus(bus);
    device_unregister(&bus->dev);
}
EXPORT_SYMBOL(pci_remove_bus);

static void pci_remove_bus_device(struct pci_dev *dev)
{
    struct pci_bus *bus = dev->subordinate;
    if (bus) {
        struct pci_dev *child, *tmp;
        list_for_each_entry_safe(child, tmp, &bus->devices, bus_list)
            pci_remove_bus_device(child);
        pci_remove_bus(bus);
    }
    pci_pme_active(dev, false);
    device_del(&dev->dev);
    down_write(&pci_bus_sem);
    list_del_init(&dev->bus_list);
    up_write(&pci_bus_sem);
    pci_bridge_d3_update(dev);
    pci_free_resources(dev);
    dev->error_state = pci_channel_io_perm_failure;
    pci_dev_put(dev);
}

void pci_stop_and_remove_bus_device(struct pci_dev *dev)
{
    pci_stop_bus_device(dev);
    pci_remove_bus_device(dev);
}
EXPORT_SYMBOL(pci_stop_and_remove_bus_device);

void pci_stop_and_remove_bus_device_locked(struct pci_dev *dev)
{
    pci_lock_rescan_remove();
    pci_stop_and_remove_bus_device(dev);
    pci_unlock_rescan_remove();
}
EXPORT_SYMBOL_GPL(pci_stop_and_remove_bus_device_locked);

void pci_stop_root_bus(struct pci_bus *bus)
{
    struct list_head *head = &bus->devices;
    for (struct list_head *p = head->prev; p != head; p = p->prev)
        pci_stop_bus_device(list_entry(p, struct pci_dev, bus_list));
    device_release_driver(bus->bridge);
}
EXPORT_SYMBOL_GPL(pci_stop_root_bus);

void pci_remove_root_bus(struct pci_bus *bus)
{
    struct pci_dev *dev, *tmp;
    struct device *bridge = bus->bridge;
    list_for_each_entry_safe(dev, tmp, &bus->devices, bus_list)
        pci_remove_bus_device(dev);
    pci_remove_bus(bus);
    device_del(bridge);
}
EXPORT_SYMBOL_GPL(pci_remove_root_bus);
