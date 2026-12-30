/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/export.h>

static struct resource *address_space(const struct resource *res)
{
    if (resource_type(res) == IORESOURCE_IO) return &ioport_resource;
    if (resource_type(res) == IORESOURCE_MEM) return &iomem_resource;
    return NULL;
}

/** @brief Prefer a matching prefetch window, falling back to ordinary memory. */
struct resource *pci_find_parent_resource(const struct pci_dev *dev, struct resource *res)
{
    struct resource *parent, *fallback = NULL;
    pci_bus_for_each_resource(dev->bus, parent) {
        if (!parent || !resource_contains(parent, res)) continue;
        if (!((parent->flags ^ res->flags) & IORESOURCE_PREFETCH)) return parent;
        if (!(parent->flags & IORESOURCE_PREFETCH)) fallback = parent;
    }
    if (!fallback && pci_is_root_bus(dev->bus) && list_empty(&dev->bus->resources))
        fallback = address_space(res);
    return fallback;
}
EXPORT_SYMBOL(pci_find_parent_resource);

int pci_claim_resource(struct pci_dev *dev, int nr)
{
    if ((unsigned int)nr >= PCI_NUM_RESOURCES) return -EINVAL;
    struct resource *res = pci_resource_n(dev, nr);
    if (res->parent) return 0;
    if (!res->flags || (res->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED))) return -EINVAL;
    struct resource *parent = pci_find_parent_resource(dev, res);
    if (!parent) return -EINVAL;
    if (!parent->parent) parent = address_space(parent);
    return parent ? request_resource(parent, res) : -EINVAL;
}
EXPORT_SYMBOL(pci_claim_resource);

/* Child address spaces must exist before any BAR under them is claimed. */
void pci_bus_claim_resources(struct pci_bus *bus)
{
    struct pci_dev *dev;
    list_for_each_entry(dev, &bus->devices, bus_list) {
        for (int nr = 0; nr < PCI_NUM_RESOURCES; ++nr) {
            struct resource *res = pci_resource_n(dev, nr);
            if (!res->parent && res->flags && !(res->flags & IORESOURCE_UNSET))
                (void)pci_claim_resource(dev, nr);
        }
    }
    struct pci_bus *child;
    list_for_each_entry(child, &bus->children, node)
        pci_bus_claim_resources(child);
}

int pci_bus_alloc_resource(struct pci_bus *bus, struct resource *res, resource_size_t size,
                           resource_size_t align, resource_size_t min, unsigned long type_mask,
                           resource_alignf alignf, void *data)
{
    struct resource *window;
    type_mask |= IORESOURCE_TYPE_BITS;
    pci_bus_for_each_resource(bus, window) {
        if (!window || !window->flags || ((window->flags ^ res->flags) & type_mask)) continue;
        if (window->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED)) continue;
        if ((window->flags & IORESOURCE_PREFETCH) && !(res->flags & IORESOURCE_PREFETCH))
            continue;
        resource_size_t bottom = window->start > min ? window->start : min;
        resource_size_t top = window->end;
        if (!(res->flags & IORESOURCE_MEM_64) && top > UINT32_MAX) top = UINT32_MAX;
        if (bottom > top) continue;
        struct resource *root = window->parent ? window : address_space(window);
        if (!root) continue;
        int rc = allocate_resource(root, res, size, bottom, top, align, alignf, data);
        if (!rc) return 0;
    }
    return -ENOMEM;
}
EXPORT_SYMBOL(pci_bus_alloc_resource);

static int program_bar(struct pci_dev *dev, int nr)
{
    struct resource *res = pci_resource_n(dev, nr);
    bool wide = !!(res->flags & IORESOURCE_MEM_64);
    int pos = nr == PCI_ROM_RESOURCE ? dev->rom_base_reg : PCI_BASE_ADDRESS_0 + nr * 4;
    if (!pos || nr > PCI_ROM_RESOURCE) return -EINVAL;
    u32 lo, hi = 0, readback;
    u32 mask = nr == PCI_ROM_RESOURCE ? PCI_ROM_ADDRESS_MASK :
               resource_type(res) == IORESOURCE_IO ? (u32)PCI_BASE_ADDRESS_IO_MASK :
                                                      (u32)PCI_BASE_ADDRESS_MEM_MASK;
    if (pci_read_config_dword(dev, pos, &lo) ||
        (wide && pci_read_config_dword(dev, pos + 4, &hi))) return -EIO;
    bool restore = false;
    u16 command = 0;
    if (wide && !dev->mmio_always_on) {
        if (pci_read_config_word(dev, PCI_COMMAND, &command)) return -EIO;
        restore = !!(command & PCI_COMMAND_MEMORY);
        if (restore && pci_write_config_word(dev, PCI_COMMAND, command & ~PCI_COMMAND_MEMORY))
            return -EIO;
    }
    u32 low = (res->start & mask) | (lo & ~mask);
    u32 high = res->start >> 32;
    bool failed = pci_write_config_dword(dev, pos, low) ||
                  (wide && pci_write_config_dword(dev, pos + 4, high)) ||
                  pci_read_config_dword(dev, pos, &readback) || ((readback ^ low) & mask) ||
                  (wide && (pci_read_config_dword(dev, pos + 4, &readback) || readback != high));
    if (failed) {
        pci_write_config_dword(dev, pos, lo);
        if (wide) pci_write_config_dword(dev, pos + 4, hi);
    }
    if (restore) pci_write_config_word(dev, PCI_COMMAND, command);
    return failed ? -EIO : 0;
}

void pci_update_resource(struct pci_dev *dev, int nr)
{
    if ((unsigned int)nr > PCI_ROM_RESOURCE) return;
    struct resource *res = pci_resource_n(dev, nr);
    if (!res->flags || (res->flags & (IORESOURCE_PCI_FIXED | IORESOURCE_UNSET))) return;
    (void)program_bar(dev, nr);
}

void pci_release_resource(struct pci_dev *dev, int nr)
{
    if ((unsigned int)nr >= PCI_NUM_RESOURCES) return;
    struct resource *res = pci_resource_n(dev, nr);
    if (!res->parent || release_resource(res)) return;
    res->end -= res->start;
    res->start = 0;
    res->flags |= IORESOURCE_UNSET;
}
EXPORT_SYMBOL(pci_release_resource);

int pci_assign_resource(struct pci_dev *dev, int nr)
{
    if (!dev || !dev->bus || (unsigned int)nr > PCI_ROM_RESOURCE) return -EINVAL;
    struct resource *res = pci_resource_n(dev, nr);
    if (res->flags & IORESOURCE_PCI_FIXED) return 0;
    if (res->parent) return -EBUSY;
    resource_size_t size = resource_size(res), align = resource_alignment(res);
    if (!align || !size) return -EINVAL;
    resource_size_t min = resource_type(res) == IORESOURCE_IO ? 0x1000 : 0x100000;
    int rc = pci_bus_alloc_resource(dev->bus, res, size, align, min, IORESOURCE_PREFETCH,
                                    pcibios_align_resource, dev);
    if (rc && (res->flags & IORESOURCE_PREFETCH))
        rc = pci_bus_alloc_resource(dev->bus, res, size, align, min, 0, pcibios_align_resource, dev);
    if (rc) return rc;
    res->flags &= ~(IORESOURCE_UNSET | IORESOURCE_STARTALIGN);
    rc = program_bar(dev, nr);
    if (rc) pci_release_resource(dev, nr);
    return rc;
}
EXPORT_SYMBOL(pci_assign_resource);

void pci_free_resources(struct pci_dev *dev)
{
    for (int i = PCI_NUM_RESOURCES - 1; i >= 0; --i)
        if (dev->resource[i].parent) remove_resource(&dev->resource[i]);
}
