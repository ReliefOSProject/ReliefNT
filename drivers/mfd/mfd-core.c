/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/errno.h>
#include <linux/irqdomain.h>
#include <linux/mfd/core.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/string.h>

#ifdef CONFIG_ACPI
static int mfd_acpi_match_child(struct device *dev, void *data)
{
    struct acpi_device *adev = to_acpi_device(dev);
    struct acpi_device_id ids[2] = { 0 };
    if (strscpy((char *)ids[0].id, data, sizeof(ids[0].id)) < 0) return 0;
    return !acpi_match_device_ids(adev, ids);
}

static void mfd_acpi_add_device(const struct mfd_cell *cell, struct platform_device *pdev)
{
    struct acpi_device *parent = ACPI_COMPANION(pdev->dev.parent);
    if (!parent) return;
    const struct mfd_cell_acpi_match *match = cell->acpi_match;
    struct acpi_device *adev = parent;
    struct device *child = NULL;
    if (match && match->pnpid) {
        child = device_find_child(&parent->dev, (void *)match->pnpid, mfd_acpi_match_child);
        if (child) adev = to_acpi_device(child);
    } else if (match) {
        struct acpi_device *found = acpi_find_child_device(parent, match->adr, false);
        if (found) adev = found;
    }
    ACPI_COMPANION_SET(&pdev->dev, adev);
    if (child) put_device(child);
}
#endif

static int mfd_translate_resource(struct resource *res, struct resource *mem_base,
                                  int irq_base, struct irq_domain *domain)
{
    if (res->start > res->end) return -EINVAL;
    res->parent = NULL;
    res->sibling = NULL;
    res->child = NULL;
    if (resource_type(res) == IORESOURCE_MEM && mem_base) {
        if (mem_base->end < mem_base->start || res->end >= resource_size(mem_base)) return -EINVAL;
        res->start += mem_base->start;
        res->end += mem_base->start;
        res->parent = mem_base;
    } else if (resource_type(res) == IORESOURCE_IRQ) {
        if (domain) {
            if (res->start != res->end) return -EINVAL;
            unsigned int irq = irq_create_mapping(domain, res->start);
            if (!irq) return -ENXIO;
            res->start = res->end = irq;
        } else {
            if (irq_base < 0 || res->end > (unsigned int)(INT32_MAX - irq_base)) return -EINVAL;
            res->start += irq_base;
            res->end += irq_base;
        }
    }
    return 0;
}

/** @brief Translate one cell's relative resources into a platform child. */
static struct platform_device *mfd_add_device(struct device *parent, int id,
                                              const struct mfd_cell *cell,
                                              struct resource *mem_base, int irq_base,
                                              struct irq_domain *domain)
{
    if (!cell->name || cell->num_resources < 0 || (cell->num_resources && !cell->resources))
        return ERR_PTR(-EINVAL);
    int devid = PLATFORM_DEVID_AUTO;
    if (id != PLATFORM_DEVID_AUTO && __builtin_add_overflow(id, cell->id, &devid))
        return ERR_PTR(-EINVAL);
    struct platform_device *pdev = platform_device_alloc(cell->name, devid);
    if (!pdev) return ERR_PTR(-ENOMEM);
    pdev->dev.parent = parent;
    if (cell->pm_runtime_no_callbacks) pm_runtime_no_callbacks(&pdev->dev);
    pdev->dev.dma_mask = parent->dma_mask;
    pdev->dev.coherent_dma_mask = parent->coherent_dma_mask;
    int ret = -ENOMEM;
    pdev->mfd_cell = kmemdup(cell, sizeof(*cell), GFP_KERNEL);
    if (!pdev->mfd_cell) goto fail;
#ifdef CONFIG_ACPI
    mfd_acpi_add_device(cell, pdev);
#endif
    ret = platform_device_add_data(pdev, cell->platform_data, cell->pdata_size);
    if (ret) goto fail;
    ret = platform_device_add_resources(pdev, cell->resources, cell->num_resources);
    if (ret) goto fail;
    for (int i = 0; i < cell->num_resources; ++i) {
        ret = mfd_translate_resource(&pdev->resource[i], mem_base, irq_base, domain);
        if (ret) goto fail;
    }
    if (cell->swnode) {
        ret = device_add_software_node(&pdev->dev, cell->swnode);
        if (ret) goto fail;
    }
    ret = platform_device_add(pdev);
    if (!ret) return pdev;
    if (cell->swnode) device_remove_software_node(&pdev->dev);
fail:
    platform_device_put(pdev);
    return ERR_PTR(ret);
}

static void mfd_remove_device(struct platform_device *pdev)
{
    const struct mfd_cell *cell = mfd_get_cell(pdev);
    if (cell->swnode) device_remove_software_node(&pdev->dev);
    platform_device_unregister(pdev);
}

int mfd_add_devices(struct device *parent, int id, const struct mfd_cell *cells, int n_devs,
                    struct resource *mem_base, int irq_base, struct irq_domain *irq_domain)
{
    if (!parent || !cells || n_devs <= 0) return -EINVAL;
    struct platform_device **added = kcalloc(n_devs, sizeof(*added), GFP_KERNEL);
    if (!added) return -ENOMEM;
    int ret = 0;
    for (int i = 0; i < n_devs; ++i) {
        added[i] = mfd_add_device(parent, id, &cells[i], mem_base, irq_base, irq_domain);
        if (IS_ERR(added[i])) {
            ret = PTR_ERR(added[i]);
            while (i) mfd_remove_device(added[--i]);
            break;
        }
    }
    kfree(added);
    return ret;
}
EXPORT_SYMBOL(mfd_add_devices);

static int mfd_remove_child(struct device *dev, void *data)
{
    if (!dev_is_platform(dev)) return 0;
    struct platform_device *pdev = to_platform_device(dev);
    const struct mfd_cell *cell = mfd_get_cell(pdev);
    if (cell && cell->level <= *(int *)data) mfd_remove_device(pdev);
    return 0;
}

void mfd_remove_devices(struct device *parent)
{
    int level = MFD_DEP_LEVEL_NORMAL;
    device_for_each_child_reverse(parent, &level, mfd_remove_child);
}
EXPORT_SYMBOL(mfd_remove_devices);

void mfd_remove_devices_late(struct device *parent)
{
    int level = MFD_DEP_LEVEL_HIGH;
    device_for_each_child_reverse(parent, &level, mfd_remove_child);
}
EXPORT_SYMBOL(mfd_remove_devices_late);

static void devm_mfd_dev_release(void *data)
{
    mfd_remove_devices(data);
}

int devm_mfd_add_devices(struct device *dev, int id, const struct mfd_cell *cells, int n_devs,
                         struct resource *mem_base, int irq_base, struct irq_domain *irq_domain)
{
    int ret = mfd_add_devices(dev, id, cells, n_devs, mem_base, irq_base, irq_domain);
    return ret ? ret : devm_add_action_or_reset(dev, devm_mfd_dev_release, dev);
}
EXPORT_SYMBOL(devm_mfd_add_devices);
