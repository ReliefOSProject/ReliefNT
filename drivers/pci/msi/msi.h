/* SPDX-License-Identifier: Apache-2.0 */
#ifndef PCI_MSI_H
#define PCI_MSI_H
#include "../pci.h"
#include <linux/msi.h>
#include <linux/irqdesc.h>
#include <linux/slab.h>

int __pci_enable_msi_range(struct pci_dev *dev, int minvec, int maxvec, struct irq_affinity *affd);
int __pci_enable_msix_range(struct pci_dev *dev, struct msix_entry *entries, int minvec,
                            int maxvec, struct irq_affinity *affd, int flags);
bool pci_setup_msi_device_domain(struct pci_dev *dev);
bool pci_setup_msix_device_domain(struct pci_dev *dev, unsigned int hwsize);
void pci_msi_shutdown(struct pci_dev *dev);
void pci_msix_shutdown(struct pci_dev *dev);
void pci_free_msi_irqs(struct pci_dev *dev);
struct msi_map pci_msix_alloc_irq_at_locked(struct pci_dev *dev, unsigned int index,
                                           const struct irq_affinity_desc *affdesc);
#endif
