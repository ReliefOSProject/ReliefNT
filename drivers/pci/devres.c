/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>

static void disable_device(struct device *dev, void *data)
{
    (void)data;
    pci_disable_device(to_pci_dev(dev));
}

int pcim_enable_device(struct pci_dev *pdev)
{
    if (devres_find(&pdev->dev, disable_device, NULL, NULL))
        return 0;
    void *res = devres_alloc(disable_device, sizeof(bool), GFP_KERNEL);
    if (!res)
        return -ENOMEM;
    int ret = pci_enable_device(pdev);
    if (ret)
        devres_free(res);
    else
        devres_add(&pdev->dev, res);
    return ret;
}
EXPORT_SYMBOL(pcim_enable_device);

static void release_bar(struct device *dev, void *data)
{
    pci_release_region(to_pci_dev(dev), *(int *)data);
}

static int match_bar(struct device *dev, void *data, void *match)
{
    (void)dev;
    return *(int *)data == *(int *)match;
}

int pcim_request_region(struct pci_dev *pdev, int bar, const char *name)
{
    int *res = devres_alloc(release_bar, sizeof(*res), GFP_KERNEL);
    if (!res)
        return -ENOMEM;
    int ret = pci_request_region(pdev, bar, name);
    if (ret) {
        devres_free(res);
        return ret;
    }
    *res = bar;
    devres_add(&pdev->dev, res);
    return 0;
}
EXPORT_SYMBOL(pcim_request_region);

void pcim_release_region(struct pci_dev *pdev, int bar)
{
    devres_release(&pdev->dev, release_bar, match_bar, &bar);
}
EXPORT_SYMBOL(pcim_release_region);

static void unmap(struct device *dev, void *data)
{
    pci_iounmap(to_pci_dev(dev), *(void **)data);
}

static int match_mapping(struct device *dev, void *data, void *addr)
{
    (void)dev;
    return *(void **)data == addr;
}

void __iomem *pcim_iomap_range(struct pci_dev *pdev, int bar, unsigned long offset,
                               unsigned long len)
{
    void **res = devres_alloc(unmap, sizeof(*res), GFP_KERNEL);
    if (!res)
        return ERR_PTR(-ENOMEM);
    *res = pci_iomap_range(pdev, bar, offset, len);
    if (!*res) {
        devres_free(res);
        return ERR_PTR(-EINVAL);
    }
    devres_add(&pdev->dev, res);
    return *res;
}
EXPORT_SYMBOL(pcim_iomap_range);

void __iomem *pcim_iomap(struct pci_dev *pdev, int bar, unsigned long maxlen)
{
    void *addr = pcim_iomap_range(pdev, bar, 0, maxlen);
    return IS_ERR(addr) ? NULL : addr;
}
EXPORT_SYMBOL(pcim_iomap);

void pcim_iounmap(struct pci_dev *pdev, void __iomem *addr)
{
    devres_release(&pdev->dev, unmap, match_mapping, addr);
}
EXPORT_SYMBOL(pcim_iounmap);

void __iomem *pcim_iomap_region(struct pci_dev *pdev, int bar, const char *name)
{
    int ret = pcim_request_region(pdev, bar, name);
    if (ret)
        return ERR_PTR(ret);
    void *addr = pcim_iomap_range(pdev, bar, 0, 0);
    if (IS_ERR(addr))
        pcim_release_region(pdev, bar);
    return addr;
}
EXPORT_SYMBOL(pcim_iomap_region);
