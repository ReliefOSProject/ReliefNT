/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/export.h>

static struct pci_bus *find_bus(struct pci_bus *bus, int number)
{
    if (bus->number == number) return bus;
    struct pci_bus *child;
    list_for_each_entry(child, &bus->children, node) {
        struct pci_bus *found = find_bus(child, number);
        if (found) return found;
    }
    return NULL;
}

struct pci_bus *pci_find_bus(int domain, int busnr)
{
    struct pci_bus *root, *bus = NULL;
    down_read(&pci_bus_sem);
    list_for_each_entry(root, &pci_root_buses, node) {
        if (pci_domain_nr(root) != domain) continue;
        bus = find_bus(root, busnr);
        if (bus) break;
    }
    up_read(&pci_bus_sem);
    return bus;
}
EXPORT_SYMBOL(pci_find_bus);

struct pci_bus *pci_find_next_bus(const struct pci_bus *from)
{
    down_read(&pci_bus_sem);
    struct list_head *p = from ? from->node.next : pci_root_buses.next;
    struct pci_bus *bus = p == &pci_root_buses ? NULL : list_entry(p, struct pci_bus, node);
    up_read(&pci_bus_sem);
    return bus;
}
EXPORT_SYMBOL(pci_find_next_bus);

struct pci_dev *pci_get_slot(struct pci_bus *bus, unsigned int devfn)
{
    if (!bus) return NULL;
    struct pci_dev *dev, *found = NULL;
    down_read(&pci_bus_sem);
    list_for_each_entry(dev, &bus->devices, bus_list) {
        if (dev->devfn != devfn) continue;
        found = pci_dev_get(dev);
        break;
    }
    up_read(&pci_bus_sem);
    return found;
}
EXPORT_SYMBOL(pci_get_slot);

struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus, unsigned int devfn)
{
    if (pci_init_devices()) return NULL;
    return pci_get_slot(pci_find_bus(domain, bus), devfn);
}
EXPORT_SYMBOL(pci_get_domain_bus_and_slot);

static int match_id(struct device *dev, const void *data)
{
    return pci_match_id(data, to_pci_dev(dev)) != NULL;
}

/** @brief Advance a referenced PCI lookup, consuming the previous reference. */
static struct pci_dev *next_matching(struct pci_dev *from, const struct pci_device_id *ids)
{
    struct device *dev = NULL;
    if (!pci_init_devices())
        dev = bus_find_device(&pci_bus_type, from ? &from->dev : NULL, ids, match_id);
    pci_dev_put(from);
    return dev ? to_pci_dev(dev) : NULL;
}

struct pci_dev *pci_get_subsys(unsigned int vendor, unsigned int device,
                                unsigned int subvendor, unsigned int subdevice, struct pci_dev *from)
{
    struct pci_device_id ids[] = { { PCI_DEVICE_SUB(vendor, device, subvendor, subdevice) }, {0} };
    return next_matching(from, ids);
}
EXPORT_SYMBOL(pci_get_subsys);

struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device, struct pci_dev *from)
{
    return pci_get_subsys(vendor, device, PCI_ANY_ID, PCI_ANY_ID, from);
}
EXPORT_SYMBOL(pci_get_device);

struct pci_dev *pci_get_class(unsigned int class, struct pci_dev *from)
{
    struct pci_device_id ids[] = { { PCI_DEVICE_CLASS(class, 0xffffff) }, {0} };
    return next_matching(from, ids);
}
EXPORT_SYMBOL(pci_get_class);

struct pci_dev *pci_get_base_class(unsigned int class, struct pci_dev *from)
{
    struct pci_device_id ids[] = { { PCI_DEVICE_CLASS(class << 16, 0xff0000) }, {0} };
    return next_matching(from, ids);
}
EXPORT_SYMBOL(pci_get_base_class);

int pci_dev_present(const struct pci_device_id *ids)
{
    struct pci_dev *dev = next_matching(NULL, ids);
    if (!dev) return 0;
    pci_dev_put(dev);
    return 1;
}
EXPORT_SYMBOL(pci_dev_present);
