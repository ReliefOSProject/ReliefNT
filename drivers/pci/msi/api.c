/* SPDX-License-Identifier: Apache-2.0 */
#include "msi.h"

int pci_msi_enabled(void)
{
    return 1;
}
EXPORT_SYMBOL(pci_msi_enabled);

int pci_msi_vec_count(struct pci_dev *dev)
{
    u16 ctrl;
    if (!dev->msi_cap) return -EINVAL;
    if (pci_read_config_word(dev, dev->msi_cap + PCI_MSI_FLAGS, &ctrl)) return -EIO;
    unsigned int order = (ctrl & PCI_MSI_FLAGS_QMASK) >> 1;
    return order > 5 ? -EINVAL : 1 << order;
}
EXPORT_SYMBOL(pci_msi_vec_count);

int pci_msix_vec_count(struct pci_dev *dev)
{
    u16 ctrl;
    if (!dev->msix_cap) return -EINVAL;
    if (pci_read_config_word(dev, dev->msix_cap + PCI_MSIX_FLAGS, &ctrl) || ctrl == UINT16_MAX)
        return -EIO;
    return 1 + (ctrl & PCI_MSIX_FLAGS_QSIZE);
}
EXPORT_SYMBOL(pci_msix_vec_count);

int pci_enable_msi(struct pci_dev *dev)
{
    int rc = __pci_enable_msi_range(dev, 1, 1, NULL);
    return rc < 0 ? rc : 0;
}
EXPORT_SYMBOL(pci_enable_msi);

int pci_enable_msix_range(struct pci_dev *dev, struct msix_entry *entries, int minvec, int maxvec)
{
    return __pci_enable_msix_range(dev, entries, minvec, maxvec, NULL, 0);
}
EXPORT_SYMBOL(pci_enable_msix_range);

void pci_disable_msi(struct pci_dev *dev)
{
    if (!dev || !dev->msi_enabled) return;
    pci_msi_shutdown(dev);
    pci_free_msi_irqs(dev);
}
EXPORT_SYMBOL(pci_disable_msi);

void pci_disable_msix(struct pci_dev *dev)
{
    if (!dev || !dev->msix_enabled) return;
    pci_msix_shutdown(dev);
    pci_free_msi_irqs(dev);
}
EXPORT_SYMBOL(pci_disable_msix);

/** @brief Negotiate MSI-X, multi-message MSI, or a routed legacy line in PCI order. */
int pci_alloc_irq_vectors_affinity(struct pci_dev *dev, unsigned int min_vecs,
                                   unsigned int max_vecs, unsigned int flags,
                                   struct irq_affinity *affd)
{
    if (!dev || !dev->bus || !min_vecs) return -EINVAL;
    if (max_vecs < min_vecs) return -ERANGE;
    if (pci_dev_msi_enabled(dev)) return -EBUSY;
    struct irq_affinity defaults = {0};
    if (!(flags & PCI_IRQ_AFFINITY)) affd = NULL;
    else if (!affd) affd = &defaults;
    int rc = -ENOSPC;
    if (flags & PCI_IRQ_MSIX) {
        rc = __pci_enable_msix_range(dev, NULL, min_vecs, max_vecs, affd, flags);
        if (rc > 0) return rc;
    }
    if (flags & PCI_IRQ_MSI) {
        rc = __pci_enable_msi_range(dev, min_vecs, max_vecs, affd);
        if (rc > 0) return rc;
    }
    if ((flags & PCI_IRQ_INTX) && min_vecs == 1 && dev->irq && irq_get_irq_data(dev->irq)) {
        if (affd) kfree(irq_create_affinity_masks(1, affd));
        pci_intx(dev, 1);
        return 1;
    }
    return rc;
}
EXPORT_SYMBOL(pci_alloc_irq_vectors_affinity);

int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int min_vecs, unsigned int max_vecs,
                          unsigned int flags)
{
    return pci_alloc_irq_vectors_affinity(dev, min_vecs, max_vecs, flags, NULL);
}
EXPORT_SYMBOL(pci_alloc_irq_vectors);

void pci_free_irq_vectors(struct pci_dev *dev)
{
    pci_disable_msix(dev);
    pci_disable_msi(dev);
}
EXPORT_SYMBOL(pci_free_irq_vectors);

/** @brief Translate a table index or MSI message offset into a logical IRQ. */
int pci_irq_vector(struct pci_dev *dev, unsigned int nr)
{
    if (!pci_dev_msi_enabled(dev)) return nr ? -EINVAL : (int)dev->irq;
    unsigned int irq = msi_get_virq(&dev->dev, nr);
    return irq ? (int)irq : -EINVAL;
}
EXPORT_SYMBOL(pci_irq_vector);

const struct cpumask *pci_irq_get_affinity(struct pci_dev *dev, int nr)
{
    int irq = pci_irq_vector(dev, nr);
    if (irq < 1) return NULL;
    struct msi_desc *desc = irq_get_msi_desc(irq);
    if (!desc) return cpu_possible_mask;
    if (!desc->affinity) return NULL;
    return &desc->affinity[dev->msi_enabled ? nr : 0].mask;
}
EXPORT_SYMBOL(pci_irq_get_affinity);

bool pci_msix_can_alloc_dyn(struct pci_dev *dev)
{
    struct irq_domain *domain = pci_msi_get_device_domain(dev);
    return dev->msix_enabled && domain &&
           (msi_get_domain_info(domain)->flags & MSI_FLAG_PCI_MSIX_ALLOC_DYN);
}
EXPORT_SYMBOL_GPL(pci_msix_can_alloc_dyn);

struct msi_map pci_msix_alloc_irq_at(struct pci_dev *dev, unsigned int index,
                                     const struct irq_affinity_desc *affdesc)
{
    if (!pci_msix_can_alloc_dyn(dev)) return (struct msi_map){ .index = -ENOTSUPP };
    msi_lock_descs(&dev->dev);
    struct msi_map map = pci_msix_alloc_irq_at_locked(dev, index, affdesc);
    msi_unlock_descs(&dev->dev);
    return map;
}
EXPORT_SYMBOL_GPL(pci_msix_alloc_irq_at);

void pci_msix_free_irq(struct pci_dev *dev, struct msi_map map)
{
    if (!pci_msix_can_alloc_dyn(dev) || map.index < 0 || map.virq < 1) return;
    msi_lock_descs(&dev->dev);
    struct msi_desc *entry = irq_get_msi_desc(map.virq);
    if (entry && entry->dev == &dev->dev && entry->msi_index == map.index)
        msi_domain_free_irqs_range_locked(&dev->dev, MSI_DEFAULT_DOMAIN, map.index, map.index);
    msi_unlock_descs(&dev->dev);
}
EXPORT_SYMBOL_GPL(pci_msix_free_irq);
