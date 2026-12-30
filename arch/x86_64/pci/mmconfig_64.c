/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/pci_x86.h>
#include <linux/pci-ecam.h>

int pci_mmcfg_arch_map(struct pci_mmcfg_region *cfg)
{
    cfg->virt = ioremap(cfg->res.start, resource_size(&cfg->res));
    return cfg->virt ? 0 : -ENOMEM;
}

void pci_mmcfg_arch_unmap(struct pci_mmcfg_region *cfg)
{
    iounmap(cfg->virt);
    cfg->virt = NULL;
}

static int pci_mmcfg_access(unsigned int segment, unsigned int bus, unsigned int devfn,
                            int reg, int len, u32 *val, bool write)
{
    if (!val || devfn > 255 || bus > 255 || segment > UINT16_MAX)
        return PCIBIOS_DEVICE_NOT_FOUND;
    if ((len != 1 && len != 2 && len != 4) || reg < 0 || reg > PCI_CFG_SPACE_EXP_SIZE - len ||
        (reg & (len - 1))) return PCIBIOS_BAD_REGISTER_NUMBER;
    unsigned long flags;
    raw_spin_lock_irqsave(&pci_config_lock, flags);
    struct pci_mmcfg_region *cfg = pci_mmconfig_lookup(segment, bus);
    if (!cfg) {
        raw_spin_unlock_irqrestore(&pci_config_lock, flags);
        if (!write) *val = UINT32_MAX;
        return PCIBIOS_DEVICE_NOT_FOUND;
    }
    void __iomem *p = cfg->virt + PCIE_ECAM_OFFSET(bus - cfg->start_bus, devfn, reg);
    if (write) {
        if (len == 1) writeb(*val, p);
        else if (len == 2) writew(*val, p);
        else writel(*val, p);
    } else {
        *val = len == 1 ? readb(p) : len == 2 ? readw(p) : readl(p);
    }
    raw_spin_unlock_irqrestore(&pci_config_lock, flags);
    return PCIBIOS_SUCCESSFUL;
}

static int pci_mmcfg_read(unsigned int segment, unsigned int bus, unsigned int devfn,
                          int reg, int len, u32 *val)
{
    return pci_mmcfg_access(segment, bus, devfn, reg, len, val, false);
}

static int pci_mmcfg_write(unsigned int segment, unsigned int bus, unsigned int devfn,
                           int reg, int len, u32 val)
{
    return pci_mmcfg_access(segment, bus, devfn, reg, len, &val, true);
}

const struct pci_raw_ops pci_mmcfg = { .read = pci_mmcfg_read, .write = pci_mmcfg_write };
