/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/pm_runtime.h>
#include <linux/acpi.h>
#include <linux/init.h>
#include <linux/sprintf.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>

LIST_HEAD(pci_root_buses);
EXPORT_SYMBOL(pci_root_buses);
DECLARE_RWSEM(pci_bus_sem);
static DEFINE_MUTEX(pci_rescan_remove_lock);

void pci_lock_rescan_remove(void)
{
    mutex_lock(&pci_rescan_remove_lock);
}
EXPORT_SYMBOL_GPL(pci_lock_rescan_remove);

void pci_unlock_rescan_remove(void)
{
    mutex_unlock(&pci_rescan_remove_lock);
}
EXPORT_SYMBOL_GPL(pci_unlock_rescan_remove);

static void pci_release_bus(struct device *dev)
{
    struct pci_bus *bus = to_pci_bus(dev);
    pci_bus_remove_resources(bus);
    put_device(bus->bridge);
    if (bus->parent) put_device(&bus->parent->dev);
    kfree(bus);
}

static struct pci_bus *pci_alloc_bus(struct pci_host_bridge *host, struct pci_dev *self,
                                     unsigned int nr, unsigned int end)
{
    struct pci_bus *bus = kzalloc(sizeof(*bus), GFP_KERNEL);
    if (!bus) return NULL;
    INIT_LIST_HEAD(&bus->node);
    INIT_LIST_HEAD(&bus->children);
    INIT_LIST_HEAD(&bus->devices);
    INIT_LIST_HEAD(&bus->slots);
    INIT_LIST_HEAD(&bus->resources);
    bus->parent = self ? self->bus : NULL;
    bus->self = self;
    bus->bridge = get_device(self ? &self->dev : &host->dev);
    if (self) get_device(&bus->parent->dev);
    bus->ops = self && host->child_ops ? host->child_ops : host->ops;
    bus->domain_nr = host->domain_nr;
    bus->sysdata = host->sysdata;
    bus->number = nr;
    bus->primary = self ? bus->parent->number : nr;
    snprintf(bus->name, sizeof(bus->name), "PCI Bus %04x:%02x", bus->domain_nr, nr);
    bus->busn_res = (struct resource){ .start = nr, .end = end,
                                       .name = bus->name, .flags = IORESOURCE_BUS };
    device_initialize(&bus->dev);
    bus->dev.parent = bus->bridge;
    dev_set_msi_domain(&bus->dev, dev_get_msi_domain(bus->bridge));
    bus->dev.class = &pcibus_class;
    bus->dev.release = pci_release_bus;
    if (dev_set_name(&bus->dev, "%04x:%02x", bus->domain_nr, nr) || device_add(&bus->dev)) {
        put_device(&bus->dev);
        return NULL;
    }
    if (bus->ops->add_bus && bus->ops->add_bus(bus)) {
        device_unregister(&bus->dev);
        return NULL;
    }
    down_write(&pci_bus_sem);
    if (self) {
        self->subordinate = bus;
        list_add_tail(&bus->node, &bus->parent->children);
    } else {
        host->bus = bus;
        list_add_tail(&bus->node, &pci_root_buses);
    }
    up_write(&pci_bus_sem);
    return bus;
}

static void pci_release_dev(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    pci_free_cap_save_buffers(pdev);
    kfree(pdev->driver_override);
    if (pdev->bus) put_device(&pdev->bus->dev);
    kfree(pdev);
}

struct pci_dev *pci_alloc_dev(struct pci_bus *bus)
{
    struct pci_dev *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev) return NULL;
    INIT_LIST_HEAD(&dev->bus_list);
    INIT_HLIST_HEAD(&dev->saved_cap_space);
    spin_lock_init(&dev->pcie_cap_lock);
    device_initialize(&dev->dev);
    dev->dev.release = pci_release_dev;
    dev->dev.bus = &pci_bus_type;
    dev->bus = bus;
    if (bus) {
        get_device(&bus->dev);
        dev->dev.parent = bus->bridge;
        dev_set_msi_domain(&dev->dev, dev_get_msi_domain(&bus->dev));
    }
    dev->current_state = PCI_UNKNOWN;
    dev->error_state = pci_channel_io_normal;
    dev->dma_mask = UINT32_MAX;
    dev->dev.dma_mask = &dev->dma_mask;
    dev->dev.dma_parms = &dev->dma_parms;
    dev->dev.coherent_dma_mask = UINT32_MAX;
    atomic_set(&dev->enable_cnt, 0);
    return dev;
}
EXPORT_SYMBOL(pci_alloc_dev);

/* Read a complete BAR while address decoding is disabled. The high dword of
 * a 64-bit BAR is never enumerated as an independent region. */
static int pci_read_base(struct pci_dev *dev, unsigned int index, int where, bool rom, int left)
{
    u32 lo, hi = 0, ml = 0, mh = 0;
    if (pci_read_config_dword(dev, where, &lo)) return 1;
    bool io = !rom && (lo & PCI_BASE_ADDRESS_SPACE_IO);
    bool wide = !rom && !io && (lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64;
    if (wide && (left < 2 || pci_read_config_dword(dev, where + 4, &hi))) return 2;
    u32 mask = rom ? PCI_ROM_ADDRESS_MASK : io ? (u32)PCI_BASE_ADDRESS_IO_MASK :
                                                (u32)PCI_BASE_ADDRESS_MEM_MASK;
    u32 probe = rom ? (lo | mask) & ~PCI_ROM_ADDRESS_ENABLE : UINT32_MAX;
    int rc = pci_write_config_dword(dev, where, probe);
    if (!rc && wide) rc = pci_write_config_dword(dev, where + 4, UINT32_MAX);
    if (!rc) rc = pci_read_config_dword(dev, where, &ml);
    if (!rc && wide) rc = pci_read_config_dword(dev, where + 4, &mh);
    pci_write_config_dword(dev, where, lo);
    if (wide) pci_write_config_dword(dev, where + 4, hi);

    int count = wide ? 2 : 1;
    if (rc || ml == UINT32_MAX) return count;
    u64 bits = ((u64)mh << 32) | (ml & mask);
    u64 base = ((u64)hi << 32) | (lo & mask);
    if (io) bits &= UINT16_MAX;
    if (!bits) return count;
    u64 size = bits & -bits;
    if ((base & (size - 1)) || base > UINT64_MAX - size + 1) return count;
    unsigned long flags = IORESOURCE_SIZEALIGN;
    if (rom) {
        flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_READONLY |
                 IORESOURCE_CACHEABLE | (lo & PCI_ROM_ADDRESS_ENABLE);
    } else if (io) {
        flags |= IORESOURCE_IO | (lo & ~mask);
    } else {
        flags |= IORESOURCE_MEM | (lo & ~mask);
        if (lo & PCI_BASE_ADDRESS_MEM_PREFETCH) flags |= IORESOURCE_PREFETCH;
        if (wide) flags |= IORESOURCE_MEM_64;
    }
    if (!base) flags |= IORESOURCE_UNSET;
    dev->resource[index] = (struct resource){ .start = base, .end = base + size - 1,
                                               .name = pci_name(dev), .flags = flags };
    return count;
}

static void pci_read_bases(struct pci_dev *dev, unsigned int bars, int rom)
{
    u16 command;
    if (pci_read_config_word(dev, PCI_COMMAND, &command) || command == UINT16_MAX) return;
    u16 disabled = command & ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY);
    bool restore = !dev->mmio_always_on && command != disabled;
    if (restore) {
        if (pci_write_config_word(dev, PCI_COMMAND, disabled)) return;
        u16 check;
        if (pci_read_config_word(dev, PCI_COMMAND, &check) ||
            (check & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY))) goto out;
    }
    for (unsigned int i = 0; i < bars; )
        i += pci_read_base(dev, i, PCI_BASE_ADDRESS_0 + 4 * i, false, bars - i);
    if (rom) {
        dev->rom_base_reg = rom;
        pci_read_base(dev, PCI_ROM_RESOURCE, rom, true, 1);
    }
out:
    if (restore) pci_write_config_word(dev, PCI_COMMAND, command);
}

static int pci_setup_device(struct pci_dev *pdev)
{
    u8 header;
    if (pci_read_config_byte(pdev, PCI_HEADER_TYPE, &header)) return -EIO;
    pdev->hdr_type = header & 0x7f;
    pdev->multifunction = !!(header & PCI_HEADER_TYPE_MFD);
    if (pdev->hdr_type > PCI_HEADER_TYPE_CARDBUS) return -ENODEV;
    u32 class_rev;
    if (pci_read_config_dword(pdev, PCI_CLASS_REVISION, &class_rev)) {
        return -EIO;
    }
    pdev->class = class_rev >> 8;
    pdev->revision = class_rev;
    pdev->pcie_cap = pci_find_capability(pdev, PCI_CAP_ID_EXP);
    if (pdev->pcie_cap)
        pci_read_config_word(pdev, pdev->pcie_cap + PCI_EXP_FLAGS, &pdev->pcie_flags_reg);
    if (pdev->hdr_type == PCI_HEADER_TYPE_BRIDGE && (pdev->pcie_flags_reg & PCI_EXP_FLAGS_VERS) >= 2) {
        u16 devctl;
        if (!pci_read_config_word(pdev, pdev->pcie_cap + PCI_EXP_DEVCTL2, &devctl))
            pdev->ari_enabled = (devctl & PCI_EXP_DEVCTL2_ARI) != 0;
    }
    pcie_capability_read_dword(pdev, PCI_EXP_DEVCAP, &pdev->devcap);
    u16 status;
    if (!pci_read_config_word(pdev, PCI_STATUS, &status))
        pdev->imm_ready = !!(status & PCI_STATUS_IMM_READY);
    pdev->cfg_size = pci_cfg_space_size(pdev);
    u8 irq;
    if (!pci_read_config_byte(pdev, PCI_INTERRUPT_PIN, &pdev->pin) && pdev->pin &&
        !pci_read_config_byte(pdev, PCI_INTERRUPT_LINE, &irq) && irq != 0xff)
        pdev->irq = irq;
    raw_spin_lock_init(&pdev->msi_lock);
    pci_msi_init(pdev);
    int sub = 0;
    if (pdev->hdr_type == PCI_HEADER_TYPE_NORMAL) sub = PCI_SUBSYSTEM_VENDOR_ID;
    else if (pdev->hdr_type == PCI_HEADER_TYPE_CARDBUS) sub = PCI_CB_SUBSYSTEM_VENDOR_ID;
    else if (pdev->hdr_type == PCI_HEADER_TYPE_BRIDGE) {
        u8 cap = pci_find_capability(pdev, PCI_CAP_ID_SSVID);
        if (cap) sub = cap + PCI_SSVID_VENDOR_ID;
    }
    if (sub) {
        u32 subsystem;
        if (!pci_read_config_dword(pdev, sub, &subsystem)) {
            pdev->subsystem_vendor = subsystem;
            pdev->subsystem_device = subsystem >> 16;
        }
    }
    int rc = dev_set_name(&pdev->dev, "%04x:%02x:%02x.%d", pci_domain_nr(pdev->bus),
                          pdev->bus->number, PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn));
    if (rc) return rc;
    pdev->mmio_always_on = (pdev->class >> 8) == PCI_CLASS_BRIDGE_HOST;
    switch (pdev->hdr_type) {
    case PCI_HEADER_TYPE_NORMAL:
        pci_read_bases(pdev, PCI_STD_NUM_BARS, PCI_ROM_ADDRESS);
        break;
    case PCI_HEADER_TYPE_BRIDGE:
        pci_read_bases(pdev, 2, PCI_ROM_ADDRESS1);
        break;
    case PCI_HEADER_TYPE_CARDBUS:
        pci_read_bases(pdev, 1, 0);
        break;
    }
    return 0;
}

/** @brief Scan one requester ID. The bus owns the returned function. */
struct pci_dev *pci_scan_single_device(struct pci_bus *bus, int devfn)
{
    if (!bus || (unsigned int)devfn > 255) return NULL;
    struct pci_dev *pdev = pci_get_slot(bus, devfn);
    if (pdev) {
        pci_dev_put(pdev);
        return pdev;
    }
    u32 id;
    if (pci_bus_read_config_dword(bus, devfn, PCI_VENDOR_ID, &id) ||
        !id || id == 0xffff0000 || (u16)id == 0xffff) return NULL;
    pdev = pci_alloc_dev(bus);
    if (!pdev) return NULL;
    pdev->devfn = devfn;
    pdev->vendor = id;
    pdev->device = id >> 16;
    if (pci_setup_device(pdev)) goto fail;
    down_write(&pci_bus_sem);
    list_add_tail(&pdev->bus_list, &bus->devices);
    up_write(&pci_bus_sem);
#ifdef CONFIG_ACPI
    struct acpi_device *companion = acpi_find_child_device(ACPI_COMPANION(bus->bridge),
        (PCI_SLOT(devfn) << 16) | PCI_FUNC(devfn), pdev->hdr_type == PCI_HEADER_TYPE_BRIDGE);
    if (companion) ACPI_COMPANION_SET(&pdev->dev, companion);
#endif
    pci_pm_init(pdev);
    pci_allocate_cap_save_buffers(pdev);
    pci_init_reset_methods(pdev);
    pm_runtime_forbid(&pdev->dev);
    pm_runtime_set_active(&pdev->dev);
    pm_runtime_enable(&pdev->dev);
    if (!device_add(&pdev->dev)) return pdev;
    pm_runtime_disable(&pdev->dev);
    pm_runtime_set_suspended(&pdev->dev);
    down_write(&pci_bus_sem);
    list_del_init(&pdev->bus_list);
    up_write(&pci_bus_sem);
fail:
    pci_dev_put(pdev);
    return NULL;
}
EXPORT_SYMBOL(pci_scan_single_device);

int pci_scan_slot(struct pci_bus *bus, int devfn)
{
    if (!bus || (unsigned int)devfn > 255 || PCI_FUNC(devfn)) return 0;
    struct pci_dev *dev = pci_scan_single_device(bus, devfn);
    if (!dev) return 0;
    int added = !dev->is_added;
    if (dev->multifunction) {
        for (int fn = 1; fn < 8; ++fn) {
            struct pci_dev *other = pci_scan_single_device(bus, devfn + fn);
            if (!other) continue;
            other->multifunction = true;
            added += !other->is_added;
        }
    }
    return added;
}
EXPORT_SYMBOL(pci_scan_slot);

/* Pass zero reserves the ranges assigned by firmware. Only then can a new
 * bridge use the first number above all the ranges already in use. */
int pci_scan_bridge(struct pci_bus *bus, struct pci_dev *dev, int max, int pass)
{
    u32 buses;
    if (pci_read_config_dword(dev, PCI_PRIMARY_BUS, &buses)) return max;
    unsigned int primary = buses & 255, secondary = (buses >> 8) & 255;
    unsigned int limit = (buses >> 16) & 255;
    bool configured = (primary == bus->number || !primary) && secondary > bus->number &&
                      secondary <= limit && limit <= bus->busn_res.end;
    if (configured == !!pass) return max;
    struct pci_host_bridge *host = pci_find_host_bridge(bus);
    if (!configured) {
        if (max >= (int)bus->busn_res.end || host->preserve_config) return max;
        secondary = max + 1;
        limit = bus->busn_res.end;
        u32 assign = (buses & 0xff000000) | (limit << 16) | (secondary << 8) | bus->number;
        if (pci_write_config_dword(dev, PCI_PRIMARY_BUS, assign)) return max;
    }

    struct pci_bus *child = dev->subordinate;
    if (!child && !pci_find_bus(pci_domain_nr(bus), secondary)) {
        child = pci_alloc_bus(host, dev, secondary, limit);
        if (child) acpi_pci_add_bus(child);
    }
    if (!child || child->number != secondary) {
        if (!configured) pci_write_config_dword(dev, PCI_PRIMARY_BUS, buses);
        return max;
    }
    pci_read_bridge_bases(child);
    unsigned int last = pci_scan_child_bus(child);
    if (!configured) {
        if (dev->hdr_type == PCI_HEADER_TYPE_CARDBUS) {
            last += 3;
            if (last > limit) last = limit;
        }
        child->busn_res.end = last;
        pci_write_config_byte(dev, PCI_SUBORDINATE_BUS, last);
    }
    if ((int)child->busn_res.end > max) max = child->busn_res.end;
    return max;
}
EXPORT_SYMBOL(pci_scan_bridge);

unsigned int pci_scan_child_bus(struct pci_bus *bus)
{
    for (int slot = 0; slot < 32; ++slot) pci_scan_slot(bus, PCI_DEVFN(slot, 0));
    int max = bus->number;
    for (int pass = 0; pass < 2; ++pass) {
        struct pci_dev *dev;
        list_for_each_entry(dev, &bus->devices, bus_list)
            if (pci_is_bridge(dev)) max = pci_scan_bridge(bus, dev, max, pass);
    }
    return max;
}
EXPORT_SYMBOL_GPL(pci_scan_child_bus);

int pci_scan_root_bus_bridge(struct pci_host_bridge *bridge)
{
    if (!bridge || !bridge->ops || bridge->bus || (unsigned int)bridge->busnr > 255)
        return -EINVAL;
    if (bridge->domain_nr < 0) bridge->domain_nr = 0;
    if (pci_find_bus(bridge->domain_nr, bridge->busnr)) return -EEXIST;
    struct resource_entry *range = resource_list_first_type(&bridge->windows, IORESOURCE_BUS);
    unsigned int end = range ? range->res->end : 255;
    if (end > 255 || end < (unsigned int)bridge->busnr) return -EINVAL;
    int rc = dev_set_name(&bridge->dev, "pci%04x:%02x", bridge->domain_nr, bridge->busnr);
    if (!rc) rc = device_add(&bridge->dev);
    if (rc) return rc;
    struct pci_bus *bus = pci_alloc_bus(bridge, NULL, bridge->busnr, end);
    if (!bus) {
        device_del(&bridge->dev);
        return -ENOMEM;
    }
    struct resource_entry *e;
    resource_list_for_each_entry(e, &bridge->windows)
        if (resource_type(e->res) != IORESOURCE_BUS) pci_bus_add_resource(bus, e->res, 0);
    acpi_pci_add_bus(bus);
    pci_scan_child_bus(bus);
    return 0;
}
EXPORT_SYMBOL(pci_scan_root_bus_bridge);

int pci_host_probe(struct pci_host_bridge *bridge)
{
    pci_lock_rescan_remove();
    int rc = pci_scan_root_bus_bridge(bridge);
    pci_unlock_rescan_remove();
    if (!rc) {
        pci_bus_claim_resources(bridge->bus);
        pci_bus_add_devices(bridge->bus);
    }
    return rc;
}
EXPORT_SYMBOL_GPL(pci_host_probe);

unsigned int pci_rescan_bus(struct pci_bus *bus)
{
    unsigned int max = pci_scan_child_bus(bus);
    pci_bus_claim_resources(bus);
    pci_bus_add_devices(bus);
    return max;
}
EXPORT_SYMBOL_GPL(pci_rescan_bus);

/** @brief Decode the I/O, memory and prefetchable memory windows of a type 1 bridge. */
void pci_read_bridge_bases(struct pci_bus *bus)
{
    struct pci_dev *dev = bus->self;
    if (!dev || dev->hdr_type != PCI_HEADER_TYPE_BRIDGE) return;
    for (unsigned int i = 0; i < 3; ++i) {
        struct resource *res = &dev->resource[PCI_BRIDGE_RESOURCES + i];
        bus->resource[i] = res;
        if (res->parent || res->child) continue;
        *res = (struct resource){ .name = pci_name(dev) };
        u64 base, limit;
        unsigned long flags = IORESOURCE_WINDOW;
        if (!i) {
            u8 lo, hi;
            if (pci_read_config_byte(dev, PCI_IO_BASE, &lo) ||
                pci_read_config_byte(dev, PCI_IO_LIMIT, &hi)) continue;
            base = (lo & PCI_IO_RANGE_MASK) << 8;
            limit = ((hi & PCI_IO_RANGE_MASK) << 8) | 0xfff;
            if ((lo & PCI_IO_RANGE_TYPE_MASK) == PCI_IO_RANGE_TYPE_32) {
                u16 b, l;
                if (pci_read_config_word(dev, PCI_IO_BASE_UPPER16, &b) ||
                    pci_read_config_word(dev, PCI_IO_LIMIT_UPPER16, &l)) continue;
                base |= (u64)b << 16;
                limit |= (u64)l << 16;
            }
            flags |= IORESOURCE_IO | (lo & PCI_IO_RANGE_TYPE_MASK);
        } else {
            u16 lo, hi;
            int where = i == 1 ? PCI_MEMORY_BASE : PCI_PREF_MEMORY_BASE;
            if (pci_read_config_word(dev, where, &lo) ||
                pci_read_config_word(dev, where + 2, &hi)) continue;
            base = (lo & PCI_MEMORY_RANGE_MASK) << 16;
            limit = ((hi & PCI_MEMORY_RANGE_MASK) << 16) | 0xfffff;
            flags |= IORESOURCE_MEM;
            if (i == 2) {
                flags |= IORESOURCE_PREFETCH | (lo & PCI_PREF_RANGE_TYPE_MASK);
                if ((lo & PCI_PREF_RANGE_TYPE_MASK) == PCI_PREF_RANGE_TYPE_64) {
                    u32 b, l;
                    if (pci_read_config_dword(dev, PCI_PREF_BASE_UPPER32, &b) ||
                        pci_read_config_dword(dev, PCI_PREF_LIMIT_UPPER32, &l)) continue;
                    if (b <= l) {
                        base |= (u64)b << 32;
                        limit |= (u64)l << 32;
                    }
                    flags |= IORESOURCE_MEM_64;
                }
            }
        }
        if (base > limit || !base) continue;
        res->start = base;
        res->end = limit;
        res->flags = flags;
    }
}

/* Some bridges alias all extended accesses onto the first 256 bytes.
 * Compare every repeated ID before advertising a larger config file. */
static bool pci_ext_cfg_is_aliased(struct pci_dev *dev)
{
    u32 id = dev->vendor | ((u32)dev->device << 16);
    for (int pos = PCI_CFG_SPACE_SIZE; pos < PCI_CFG_SPACE_EXP_SIZE; pos += PCI_CFG_SPACE_SIZE) {
        u32 value;
        if (pci_read_config_dword(dev, pos, &value) || value != id) return false;
    }
    return true;
}

int pci_cfg_space_size(struct pci_dev *dev)
{
    if (!pci_is_pcie(dev) && (dev->class >> 8) != PCI_CLASS_BRIDGE_HOST) {
        int cap = pci_find_capability(dev, PCI_CAP_ID_PCIX);
        u32 status;
        if (!cap || pci_read_config_dword(dev, cap + PCI_X_STATUS, &status) ||
            !(status & (PCI_X_STATUS_266MHZ | PCI_X_STATUS_533MHZ))) return PCI_CFG_SPACE_SIZE;
    }
    u32 header;
    if (pci_read_config_dword(dev, PCI_CFG_SPACE_SIZE, &header) || header == UINT32_MAX ||
        pci_ext_cfg_is_aliased(dev)) return PCI_CFG_SPACE_SIZE;
    return PCI_CFG_SPACE_EXP_SIZE;
}
