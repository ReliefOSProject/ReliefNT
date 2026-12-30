/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_PCI_X86_H
#define _ASM_X86_PCI_X86_H
#include <linux/pci.h>

struct pci_raw_ops {
    int (*read)(unsigned int domain, unsigned int bus, unsigned int devfn,
                int reg, int len, u32 *val);
    int (*write)(unsigned int domain, unsigned int bus, unsigned int devfn,
                 int reg, int len, u32 val);
};
extern const struct pci_raw_ops pci_direct_conf1;
extern const struct pci_raw_ops *raw_pci_ops, *raw_pci_ext_ops;
extern struct pci_ops pci_root_ops;
int raw_pci_read(unsigned int domain, unsigned int bus, unsigned int devfn, int reg, int len, u32 *val);
int raw_pci_write(unsigned int domain, unsigned int bus, unsigned int devfn, int reg, int len, u32 val);
#define PCI_MMCFG_RESOURCE_NAME_LEN 30
#define PCI_MMCFG_BUS_OFFSET(bus) ((resource_size_t)(bus) << 20)
struct pci_mmcfg_region {
    struct list_head list;
    struct resource res;
    u64 address;
    char __iomem *virt;
    u16 segment;
    u8 start_bus, end_bus;
    char name[PCI_MMCFG_RESOURCE_NAME_LEN];
};
extern struct list_head pci_mmcfg_list;
extern const struct pci_raw_ops pci_mmcfg;
extern raw_spinlock_t pci_config_lock;
int pci_mmcfg_arch_map(struct pci_mmcfg_region *cfg);
void pci_mmcfg_arch_unmap(struct pci_mmcfg_region *cfg);
void pci_mmcfg_early_init(void);
int pci_mmconfig_insert(struct device *dev, u16 seg, u8 start, u8 end, phys_addr_t addr);
int pci_mmconfig_delete(u16 seg, u8 start, u8 end);
struct pci_mmcfg_region *pci_mmconfig_lookup(int segment, int bus);
int pcibios_init(void);
#endif
