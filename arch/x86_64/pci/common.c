/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/pci_x86.h>
#include <reliefnt/memory_topology.h>
#include <asm/acpi.h>

const struct pci_raw_ops *raw_pci_ops = &pci_direct_conf1;
const struct pci_raw_ops *raw_pci_ext_ops;

int raw_pci_read(unsigned int domain, unsigned int bus, unsigned int devfn, int reg, int len, u32 *val)
{
    const struct pci_raw_ops *ops = !domain && reg < PCI_CFG_SPACE_SIZE && raw_pci_ops ?
                                    raw_pci_ops : raw_pci_ext_ops;
    if (!ops) return PCIBIOS_BAD_REGISTER_NUMBER;
    return ops->read(domain, bus, devfn, reg, len, val);
}

int raw_pci_write(unsigned int domain, unsigned int bus, unsigned int devfn, int reg, int len, u32 val)
{
    const struct pci_raw_ops *ops = !domain && reg < PCI_CFG_SPACE_SIZE && raw_pci_ops ?
                                    raw_pci_ops : raw_pci_ext_ops;
    if (!ops) return PCIBIOS_BAD_REGISTER_NUMBER;
    return ops->write(domain, bus, devfn, reg, len, val);
}

static int pci_read(struct pci_bus *bus, unsigned int devfn, int reg, int len, u32 *val)
{
    return raw_pci_read(pci_domain_nr(bus), bus->number, devfn, reg, len, val);
}

static int pci_write(struct pci_bus *bus, unsigned int devfn, int reg, int len, u32 val)
{
    return raw_pci_write(pci_domain_nr(bus), bus->number, devfn, reg, len, val);
}

struct pci_ops pci_root_ops = { .read = pci_read, .write = pci_write };

/** @brief Keep address assignment outside firmware, RAM and legacy ISA aliases. */
resource_size_t pcibios_align_resource(void *data, const struct resource *res,
                                        resource_size_t size, resource_size_t align)
{
    (void)data;
    u64 start = res->start;
    if (resource_type(res) == IORESOURCE_IO)
        return start & 0x300 ? (start + 0x3ff) & ~0x3ffull : start;
    const struct mm_topology *map = mm_bootstrap_topology();
    if (!map) return UINT64_MAX;
    while (start <= res->end && size - 1 <= res->end - start) {
        u64 end = start + size - 1;
        u64 next = start;
        for (size_t i = 0; i < map->range_count && map->ranges[i].start <= end; ++i)
            if (map->ranges[i].end > next) next = map->ranges[i].end;
        for (u32 i = 0; i < x86_acpi_reservation_count(); ++i) {
            u64 at, len;
            if (x86_acpi_reservation(i, &at, &len) && at <= end && len <= UINT64_MAX - at &&
                at + len > next) next = at + len;
        }
        if (next == start) return start;
        if (next > UINT64_MAX - (align - 1)) break;
        start = (next + align - 1) & ~(align - 1);
    }
    return UINT64_MAX;
}
