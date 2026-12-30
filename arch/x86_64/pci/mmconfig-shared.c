/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/pci_x86.h>
#include <linux/acpi.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/printk.h>
#include <reliefnt/memory_topology.h>

LIST_HEAD(pci_mmcfg_list);
static DEFINE_MUTEX(pci_mmcfg_lock);

/* Region lookup runs inside pci_config_lock. Region insertion and removal
 * use the same lock only while publishing or detaching a complete window. */
struct pci_mmcfg_region *pci_mmconfig_lookup(int segment, int bus)
{
    struct pci_mmcfg_region *cfg;
    list_for_each_entry(cfg, &pci_mmcfg_list, list)
        if (cfg->segment == segment && bus >= cfg->start_bus && bus <= cfg->end_bus)
            return cfg;
    return NULL;
}

static bool pci_mmcfg_reserved(u64 start, u64 end)
{
    const struct mm_topology *map = mm_bootstrap_topology();
    if (!map) return false;
    for (size_t i = 0; i < map->range_count; ++i) {
        const struct mm_topology_range *region = map->ranges + i;
        if (region->start > end) break;
        if (region->end > start && (region->flags & MM_TOPOLOGY_RAM)) return false;
    }
    return true;
}

int pci_mmconfig_insert(struct device *dev, u16 seg, u8 start, u8 end, phys_addr_t addr)
{
    (void)dev;
    if (!addr || (addr & (PCI_MMCFG_BUS_OFFSET(1) - 1)) || start > end ||
        addr > UINT64_MAX - (PCI_MMCFG_BUS_OFFSET(end + 1) - 1)) return -EINVAL;
    u64 first = addr + PCI_MMCFG_BUS_OFFSET(start);
    u64 last = addr + PCI_MMCFG_BUS_OFFSET(end + 1) - 1;
    if (!pci_mmcfg_reserved(first, last)) return -EBUSY;
    mutex_lock(&pci_mmcfg_lock);
    int rc = -EEXIST;
    struct pci_mmcfg_region *cfg;
    list_for_each_entry(cfg, &pci_mmcfg_list, list)
        if (cfg->segment == seg && end >= cfg->start_bus && start <= cfg->end_bus) goto out;
    cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
    if (!cfg) { rc = -ENOMEM; goto out; }
    cfg->segment = seg;
    cfg->start_bus = start;
    cfg->end_bus = end;
    cfg->address = addr;
    snprintf(cfg->name, sizeof(cfg->name), "PCI MMCONFIG %04x [bus %02x-%02x]", seg, start, end);
    cfg->res = (struct resource){
        .name = cfg->name, .flags = IORESOURCE_MEM | IORESOURCE_BUSY, .start = first, .end = last,
    };
    rc = request_resource(&iomem_resource, &cfg->res);
    if (rc) goto fail;
    rc = pci_mmcfg_arch_map(cfg);
    if (rc) {
        release_resource(&cfg->res);
        goto fail;
    }
    unsigned long flags;
    raw_spin_lock_irqsave(&pci_config_lock, flags);
    list_add_tail(&cfg->list, &pci_mmcfg_list);
    raw_pci_ext_ops = &pci_mmcfg;
    raw_spin_unlock_irqrestore(&pci_config_lock, flags);
    pr_info("%s at 0x%llx\n", cfg->name, (unsigned long long)first);
    goto out;
fail:
    kfree(cfg);
out:
    mutex_unlock(&pci_mmcfg_lock);
    return rc;
}

int pci_mmconfig_delete(u16 seg, u8 start, u8 end)
{
    int rc = -ENOENT;
    mutex_lock(&pci_mmcfg_lock);
    struct pci_mmcfg_region *cfg = pci_mmconfig_lookup(seg, start);
    if (cfg && cfg->start_bus == start && cfg->end_bus == end) {
        unsigned long flags;
        raw_spin_lock_irqsave(&pci_config_lock, flags);
        list_del(&cfg->list);
        if (list_empty(&pci_mmcfg_list)) raw_pci_ext_ops = NULL;
        raw_spin_unlock_irqrestore(&pci_config_lock, flags);
        pci_mmcfg_arch_unmap(cfg);
        release_resource(&cfg->res);
        kfree(cfg);
        rc = 0;
    }
    mutex_unlock(&pci_mmcfg_lock);
    return rc;
}

static int pci_parse_mcfg(struct acpi_table_header *table)
{
    const struct acpi_table_mcfg *mcfg = (const void *)table;
    const struct acpi_mcfg_allocation *entries = (const void *)(mcfg + 1);
    if (table->length < sizeof(*mcfg) || (table->length - sizeof(*mcfg)) % sizeof(*entries))
        return -EINVAL;
    unsigned int count = (table->length - sizeof(*mcfg)) / sizeof(*entries);
    int rc = -ENODEV;
    for (unsigned int i = 0; i < count; ++i) {
        const struct acpi_mcfg_allocation *a = entries + i;
        int error = pci_mmconfig_insert(NULL, a->pci_segment, a->start_bus_number,
                                        a->end_bus_number, a->address);
        if (!error) rc = 0;
        else pr_warn("PCI: ignored MCFG segment %u buses %02x-%02x (%d)\n",
                     a->pci_segment, a->start_bus_number, a->end_bus_number, error);
    }
    return rc;
}

void pci_mmcfg_early_init(void)
{
    acpi_table_parse(ACPI_SIG_MCFG, pci_parse_mcfg);
}
