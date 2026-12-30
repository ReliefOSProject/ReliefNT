/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRIVERS_PCI_ECAM_H
#define DRIVERS_PCI_ECAM_H
#include <linux/pci.h>
#define PCIE_ECAM_BUS_SHIFT 20
#define PCIE_ECAM_DEVFN_SHIFT 12
#define PCIE_ECAM_BUS_MASK 0xffU
#define PCIE_ECAM_DEVFN_MASK 0xffU
#define PCIE_ECAM_REG_MASK 0xfffU
#define PCIE_ECAM_BUS(n) (((n) & PCIE_ECAM_BUS_MASK) << PCIE_ECAM_BUS_SHIFT)
#define PCIE_ECAM_DEVFN(n) (((n) & PCIE_ECAM_DEVFN_MASK) << PCIE_ECAM_DEVFN_SHIFT)
#define PCIE_ECAM_REG(n) ((n) & PCIE_ECAM_REG_MASK)
#define PCIE_ECAM_OFFSET(bus, devfn, where) \
    (PCIE_ECAM_BUS(bus) | PCIE_ECAM_DEVFN(devfn) | PCIE_ECAM_REG(where))

struct pci_config_window;
struct pci_ecam_ops {
    unsigned int bus_shift;
    struct pci_ops pci_ops;
    int (*init)(struct pci_config_window *);
};
struct pci_config_window {
    struct resource res, busr;
    unsigned int bus_shift;
    void *priv;
    const struct pci_ecam_ops *ops;
    union { void __iomem *win; void __iomem **winp; };
    struct device *parent;
};
struct pci_config_window *pci_ecam_create(struct device *dev, struct resource *cfgres,
                                           struct resource *busr, const struct pci_ecam_ops *ops);
void pci_ecam_free(struct pci_config_window *cfg);
void __iomem *pci_ecam_map_bus(struct pci_bus *bus, unsigned int devfn, int where);
extern const struct pci_ecam_ops pci_generic_ecam_ops;
#endif
