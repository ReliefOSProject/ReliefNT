/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <reliefnt/export.h>

void devm_ioremap_release(struct device *dev, void *res)
{
    (void)dev;
    iounmap(*(void __iomem **)res);
}
EXPORT_SYMBOL(devm_ioremap_release);

static int match_mapping(struct device *dev, void *res, void *addr)
{
    (void)dev;
    return *(void __iomem **)res == addr;
}

static void __iomem *map_resource(struct device *dev, resource_size_t offset, resource_size_t size, bool wc)
{
    void __iomem **res = devres_alloc(devm_ioremap_release, sizeof(*res), GFP_KERNEL);
    if (!res)
        return NULL;
    *res = wc ? ioremap_wc(offset, size) : ioremap(offset, size);
    if (!*res) {
        devres_free(res);
        return NULL;
    }
    devres_add(dev, res);
    return *res;
}

void __iomem *devm_ioremap(struct device *dev, resource_size_t offset, resource_size_t size)
{
    return map_resource(dev, offset, size, false);
}
EXPORT_SYMBOL(devm_ioremap);

void __iomem *devm_ioremap_wc(struct device *dev, resource_size_t offset, resource_size_t size)
{
    return map_resource(dev, offset, size, true);
}
EXPORT_SYMBOL(devm_ioremap_wc);

void __iomem *devm_ioremap_uc(struct device *dev, resource_size_t offset, resource_size_t size)
{
    return devm_ioremap(dev, offset, size);
}
EXPORT_SYMBOL(devm_ioremap_uc);

void devm_iounmap(struct device *dev, void __iomem *addr)
{
    devres_release(dev, devm_ioremap_release, match_mapping, addr);
}
EXPORT_SYMBOL(devm_iounmap);

void __iomem *devm_ioremap_resource(struct device *dev, const struct resource *res)
{
    if (!res || resource_type(res) != IORESOURCE_MEM || res->end < res->start ||
        !resource_size(res) || (res->flags & (IORESOURCE_DISABLED | IORESOURCE_UNSET)))
        return ERR_PTR(-EINVAL);

    /* Acquire the region first so detach removes the mapping before it can
     * be claimed by another driver. Roll back both on probe failure. */
    resource_size_t size = resource_size(res);
    if (!devm_request_mem_region(dev, res->start, size, dev_name(dev)))
        return ERR_PTR(-EBUSY);
    void __iomem *addr = devm_ioremap(dev, res->start, size);
    if (!addr) {
        devm_release_mem_region(dev, res->start, size);
        return ERR_PTR(-ENOMEM);
    }
    return addr;
}
EXPORT_SYMBOL(devm_ioremap_resource);
