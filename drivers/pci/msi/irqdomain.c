/* SPDX-License-Identifier: Apache-2.0 */
#include "msi.h"

struct irq_domain *pci_msi_get_device_domain(struct pci_dev *dev)
{
    return msi_get_device_domain(&dev->dev, MSI_DEFAULT_DOMAIN);
}
EXPORT_SYMBOL_GPL(pci_msi_get_device_domain);

static void pci_msi_domain_write_msg(struct irq_data *data, struct msi_msg *msg)
{
    struct msi_desc *entry = irq_data_get_msi_desc(data);
    /* Multiple MSI messages share the first vector's address and data. */
    if (entry && entry->irq == data->irq) __pci_write_msi_msg(entry, msg);
}

static int pci_msi_set_affinity(struct irq_data *data, const struct cpumask *mask, bool force)
{
    struct irq_data *parent = data->parent_data;
    struct msi_desc *desc = irq_data_get_msi_desc(data);
    if (!parent || !parent->chip || !parent->chip->irq_set_affinity ||
        !desc || desc->nvec_used != 1 || desc->pci.msi_attrib.is_virtual)
        return -EINVAL;
    int rc = parent->chip->irq_set_affinity(parent, mask, force);
    if (rc < 0) return rc;
    struct msi_msg msg = {0};
    int ret = irq_chip_compose_msi_msg(data, &msg);
    if (ret) return ret;
    pci_msi_domain_write_msg(data, &msg);
    return rc;
}

static void pci_msi_set_desc(msi_alloc_info_t *arg, struct msi_desc *entry)
{
    struct pci_dev *dev = to_pci_dev(entry->dev);
    arg->type = entry->pci.msi_attrib.is_msix ? X86_IRQ_ALLOC_TYPE_PCI_MSIX : X86_IRQ_ALLOC_TYPE_PCI_MSI;
    arg->devid = (dev->bus->number << 8) | dev->devfn;
    arg->desc = entry;
    arg->hwirq = entry->msi_index;
}

#define PCI_MSI_DOMAIN_FLAGS (MSI_FLAG_ACTIVATE_EARLY | MSI_FLAG_DEV_SYSFS | MSI_FLAG_FREE_MSI_DESCS)
#define PCI_MSI_CHIP_INIT { .irq_mask = pci_msi_mask_irq, .irq_unmask = pci_msi_unmask_irq, \
                            .irq_set_affinity = pci_msi_set_affinity, \
                            .irq_write_msi_msg = pci_msi_domain_write_msg }

static const struct msi_domain_template pci_msi_template = {
    .name = "PCI-MSI",
    .chip = PCI_MSI_CHIP_INIT,
    .ops = { .set_desc = pci_msi_set_desc },
    .info = {
        .flags = PCI_MSI_DOMAIN_FLAGS | MSI_FLAG_MULTI_PCI_MSI,
        .bus_token = DOMAIN_BUS_PCI_DEVICE_MSI,
        .handler = handle_edge_irq, .handler_name = "edge",
    },
};

static const struct msi_domain_template pci_msix_template = {
    .name = "PCI-MSIX",
    .chip = PCI_MSI_CHIP_INIT,
    .ops = { .set_desc = pci_msi_set_desc },
    .info = {
        .flags = PCI_MSI_DOMAIN_FLAGS | MSI_FLAG_PCI_MSIX | MSI_FLAG_PCI_MSIX_ALLOC_DYN,
        .bus_token = DOMAIN_BUS_PCI_DEVICE_MSIX,
        .handler = handle_edge_irq, .handler_name = "edge",
    },
};

bool pci_setup_msi_device_domain(struct pci_dev *dev)
{
    return msi_create_device_irq_domain(&dev->dev, MSI_DEFAULT_DOMAIN,
                                        &pci_msi_template, 32, dev, dev);
}

bool pci_setup_msix_device_domain(struct pci_dev *dev, unsigned int hwsize)
{
    return msi_create_device_irq_domain(&dev->dev, MSI_DEFAULT_DOMAIN,
                                        &pci_msix_template, hwsize, dev, dev);
}
