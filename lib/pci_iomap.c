/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>
#include <linux/export.h>

void __iomem *pci_iomap_range(struct pci_dev *pdev, int bar, unsigned long offset,
                              unsigned long maxlen)
{
    if (!pdev || (unsigned int)bar >= PCI_NUM_RESOURCES) return NULL;
    struct resource *res = pci_resource_n(pdev, bar);
    if (!res || !res->start || res->end < res->start || offset >= resource_size(res) ||
        (res->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED)))
        return NULL;
    resource_size_t start = res->start + offset;
    resource_size_t len = resource_size(res) - offset;
    if (maxlen && maxlen < len)
        len = maxlen;
    if (resource_type(res) == IORESOURCE_IO)
        return len <= 0x10000 ? ioport_map(start, len) : NULL;
    if (resource_type(res) != IORESOURCE_MEM)
        return NULL;
    return ioremap(start, len);
}
EXPORT_SYMBOL(pci_iomap_range);

void __iomem *pci_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
    return pci_iomap_range(pdev, bar, 0, maxlen);
}
EXPORT_SYMBOL(pci_iomap);

void pci_iounmap(struct pci_dev *pdev, void __iomem *addr)
{
    (void)pdev;
    if (__is_ioport(addr))
        ioport_unmap(addr);
    else
        iounmap(addr);
}
EXPORT_SYMBOL(pci_iounmap);
