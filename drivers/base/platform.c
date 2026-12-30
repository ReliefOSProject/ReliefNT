/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/platform_device.h>
#include <linux/acpi.h>
#include <linux/property.h>
#include <linux/errno.h>
#include <linux/idr.h>
#include <linux/pm_domain.h>

static DEFINE_IDR(platform_ids);
struct device platform_bus = { .init_name = "platform" };
EXPORT_SYMBOL(platform_bus);

static int platform_match(struct device *dev, const struct device_driver *driver)
{
    struct platform_device *pdev = to_platform_device(dev);
#ifdef CONFIG_ACPI
    if (acpi_match_device(driver->acpi_match_table, dev)) return 1;
#endif
    const struct platform_device_id *id = to_platform_driver(driver)->id_table;
    if (!id)
        return !__builtin_strcmp(pdev->name, driver->name);
    for (; id->name[0]; ++id) {
        if (!__builtin_strcmp(pdev->name, id->name)) {
            pdev->id_entry = id;
            return 1;
        }
    }
    return 0;
}

static int platform_probe(struct device *dev)
{
    struct platform_driver *drv = to_platform_driver(dev->driver);
    int ret = dev_pm_domain_attach(dev, true);
    if (!ret && drv->probe) {
        ret = drv->probe(to_platform_device(dev));
        if (ret) dev_pm_domain_detach(dev, true);
    }
    if (ret) to_platform_device(dev)->id_entry = NULL;
    return ret;
}

static void platform_remove(struct device *dev)
{
    struct platform_driver *drv = to_platform_driver(dev->driver);
    if (drv->remove)
        drv->remove(to_platform_device(dev));
    dev_pm_domain_detach(dev, true);
    to_platform_device(dev)->id_entry = NULL;
}

static void platform_shutdown(struct device *dev)
{
    if (dev->driver && to_platform_driver(dev->driver)->shutdown)
        to_platform_driver(dev->driver)->shutdown(to_platform_device(dev));
}

static int platform_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    int ret = acpi_device_uevent_modalias(dev, env);
    if (ret != -ENODEV) return ret;
    return add_uevent_var(env, "MODALIAS=platform:%s", to_platform_device((struct device *)dev)->name);
}

static ssize_t modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    int len = acpi_device_modalias(dev, buf, PAGE_SIZE - 1);
    return len == -ENODEV ? sysfs_emit(buf, "platform:%s\n", to_platform_device(dev)->name) : len;
}
static DEVICE_ATTR_RO(modalias);
static struct attribute *platform_dev_attrs[] = { &dev_attr_modalias.attr, NULL };
ATTRIBUTE_GROUPS(platform_dev);

const struct bus_type platform_bus_type = {
    .uevent = platform_uevent, .dev_groups = platform_dev_groups,
    .name = "platform", .match = platform_match, .probe = platform_probe,
    .remove = platform_remove, .shutdown = platform_shutdown,
};
EXPORT_SYMBOL(platform_bus_type);

static int platform_bus_init(void)
{
    if (device_is_registered(&platform_bus))
        return 0;
    int ret = bus_register(&platform_bus_type);
    if (ret)
        return ret;
    ret = device_register(&platform_bus);
    if (ret) {
        put_device(&platform_bus);
        bus_unregister(&platform_bus_type);
    }
    return ret;
}

int __platform_driver_register(struct platform_driver *drv, struct module *owner)
{
    int ret = platform_bus_init();
    if (ret)
        return ret;
    drv->driver.owner = owner;
    drv->driver.bus = &platform_bus_type;
    return driver_register(&drv->driver);
}
EXPORT_SYMBOL(__platform_driver_register);

void platform_driver_unregister(struct platform_driver *drv)
{
    driver_unregister(&drv->driver);
}
EXPORT_SYMBOL(platform_driver_unregister);

static void platform_release(struct device *dev)
{
    struct platform_device *pdev = to_platform_device(dev);
    kfree(dev->platform_data);
    kfree(pdev->mfd_cell);
    kfree(pdev->resource);
    kfree(pdev);
}

struct platform_device *platform_device_alloc(const char *name, int id)
{
    if (!name)
        return NULL;
    size_t bytes = __builtin_strlen(name) + 1;
    struct platform_device *pdev = kzalloc(sizeof(*pdev) + bytes, GFP_KERNEL);
    if (!pdev)
        return NULL;
    pdev->name = __builtin_memcpy(pdev + 1, name, bytes);
    pdev->id = id;
    pdev->dev.release = platform_release;
    device_initialize(&pdev->dev);
    return pdev;
}
EXPORT_SYMBOL(platform_device_alloc);

int platform_device_add_resources(struct platform_device *pdev, const struct resource *res,
                                  unsigned int num)
{
    if (device_is_registered(&pdev->dev) || (num && !res))
        return -EINVAL;
    struct resource *copy = num ? kmemdup(res, num * sizeof(*res), GFP_KERNEL) : NULL;
    if (num && !copy)
        return -ENOMEM;
    kfree(pdev->resource);
    pdev->resource = copy;
    pdev->num_resources = num;
    return 0;
}
EXPORT_SYMBOL(platform_device_add_resources);

int platform_device_add_data(struct platform_device *pdev, const void *data, size_t size)
{
    if (device_is_registered(&pdev->dev) || (size && !data))
        return -EINVAL;
    void *copy = size ? kmemdup(data, size, GFP_KERNEL) : NULL;
    if (size && !copy)
        return -ENOMEM;
    kfree(pdev->dev.platform_data);
    pdev->dev.platform_data = copy;
    return 0;
}
EXPORT_SYMBOL(platform_device_add_data);

static void drop_resources(struct platform_device *pdev, unsigned int count)
{
    while (count) {
        struct resource *res = &pdev->resource[--count];
        if (res->parent)
            remove_resource(res);
    }
    if (pdev->id_auto) {
        idr_remove(&platform_ids, pdev->id);
        pdev->id_auto = false;
        pdev->id = PLATFORM_DEVID_AUTO;
    }
}

int platform_device_add(struct platform_device *pdev)
{
    if (!pdev || !pdev->name || !*pdev->name || device_is_registered(&pdev->dev) ||
        (pdev->num_resources && !pdev->resource))
        return -EINVAL;
    int ret = platform_bus_init();
    if (ret)
        return ret;
    if (!pdev->dev.parent)
        pdev->dev.parent = &platform_bus;
    pdev->dev.bus = &platform_bus_type;
    if (pdev->id == PLATFORM_DEVID_AUTO) {
        ret = idr_alloc(&platform_ids, pdev, 0, 0, GFP_KERNEL);
        if (ret < 0)
            return ret;
        pdev->id_auto = true;
        pdev->id = ret;
    }
    if (pdev->id == PLATFORM_DEVID_NONE)
        ret = dev_set_name(&pdev->dev, "%s", pdev->name);
    else
        ret = dev_set_name(&pdev->dev, pdev->id_auto ? "%s.%d.auto" : "%s.%d", pdev->name, pdev->id);
    if (ret) {
        drop_resources(pdev, 0);
        return ret;
    }
    unsigned int i;
    for (i = 0; i < pdev->num_resources; ++i) {
        struct resource *res = &pdev->resource[i];
        struct resource *root = res->parent;
        if (!res->name)
            res->name = dev_name(&pdev->dev);
        if (!root && resource_type(res) == IORESOURCE_MEM)
            root = &iomem_resource;
        if (!root && resource_type(res) == IORESOURCE_IO)
            root = &ioport_resource;
        if (!root)
            continue;
        res->child = res->sibling = res->parent = NULL;
        ret = request_resource(root, res);
        if (ret)
            goto fail;
    }
    ret = device_add(&pdev->dev);
    if (!ret)
        return 0;
fail:
    drop_resources(pdev, i);
    return ret;
}
EXPORT_SYMBOL(platform_device_add);

void platform_device_del(struct platform_device *pdev)
{
    if (!pdev || !device_is_registered(&pdev->dev))
        return;
    device_del(&pdev->dev);
    drop_resources(pdev, pdev->num_resources);
}
EXPORT_SYMBOL(platform_device_del);

void platform_device_put(struct platform_device *pdev)
{
    if (pdev)
        put_device(&pdev->dev);
}
EXPORT_SYMBOL(platform_device_put);

int platform_device_register(struct platform_device *pdev)
{
    device_initialize(&pdev->dev);
    return platform_device_add(pdev);
}
EXPORT_SYMBOL(platform_device_register);

void platform_device_unregister(struct platform_device *pdev)
{
    if (!IS_ERR_OR_NULL(pdev) && device_is_registered(&pdev->dev)) {
        platform_device_del(pdev);
        platform_device_put(pdev);
    }
}
EXPORT_SYMBOL(platform_device_unregister);

struct platform_device *platform_device_register_full(const struct platform_device_info *info)
{
    struct platform_device *pdev = platform_device_alloc(info->name, info->id);
    if (!pdev)
        return ERR_PTR(-ENOMEM);
    pdev->dev.parent = info->parent;
    device_set_node(&pdev->dev, info->fwnode);
    if (info->dma_mask) {
        pdev->platform_dma_mask = info->dma_mask;
        pdev->dev.dma_mask = &pdev->platform_dma_mask;
        pdev->dev.coherent_dma_mask = info->dma_mask;
    }
    int ret = platform_device_add_resources(pdev, info->res, info->num_res);
    if (!ret)
        ret = platform_device_add_data(pdev, info->data, info->size_data);
    if (!ret && info->properties)
        ret = device_create_managed_software_node(&pdev->dev, info->properties, NULL);
    if (!ret)
        ret = platform_device_add(pdev);
    if (ret) {
        platform_device_put(pdev);
        return ERR_PTR(ret);
    }
    return pdev;
}
EXPORT_SYMBOL(platform_device_register_full);

struct resource *platform_get_resource(struct platform_device *pdev, unsigned int type,
                                       unsigned int index)
{
    for (unsigned int i = 0; i < pdev->num_resources; ++i)
        if (resource_type(&pdev->resource[i]) == type && !index--)
            return &pdev->resource[i];
    return NULL;
}
EXPORT_SYMBOL(platform_get_resource);

struct resource *platform_get_resource_byname(struct platform_device *pdev, unsigned int type,
                                              const char *name)
{
    for (unsigned int i = 0; i < pdev->num_resources; ++i) {
        struct resource *res = &pdev->resource[i];
        if (resource_type(res) == type && res->name && !__builtin_strcmp(res->name, name))
            return res;
    }
    return NULL;
}
EXPORT_SYMBOL(platform_get_resource_byname);

void __iomem *devm_platform_get_and_ioremap_resource(struct platform_device *pdev,
                                                    unsigned int index, struct resource **res)
{
    struct resource *mem = platform_get_resource(pdev, IORESOURCE_MEM, index);
    if (res)
        *res = mem;
    return devm_ioremap_resource(&pdev->dev, mem);
}
EXPORT_SYMBOL(devm_platform_get_and_ioremap_resource);

void __iomem *devm_platform_ioremap_resource(struct platform_device *pdev, unsigned int index)
{
    return devm_platform_get_and_ioremap_resource(pdev, index, NULL);
}
EXPORT_SYMBOL(devm_platform_ioremap_resource);

void __iomem *devm_platform_ioremap_resource_byname(struct platform_device *pdev, const char *name)
{
    return devm_ioremap_resource(&pdev->dev, platform_get_resource_byname(pdev, IORESOURCE_MEM, name));
}
EXPORT_SYMBOL(devm_platform_ioremap_resource_byname);

static int resource_irq(const struct resource *res)
{
    if (!res || !res->start || res->start > INT32_MAX ||
        (res->flags & (IORESOURCE_UNSET | IORESOURCE_DISABLED)))
        return -ENXIO;
    return (int)res->start;
}

int platform_get_irq_optional(struct platform_device *pdev, unsigned int index)
{
    int irq = resource_irq(platform_get_resource(pdev, IORESOURCE_IRQ, index));
    if (irq != -ENXIO) return irq;
    if (!index && ACPI_COMPANION(&pdev->dev)) {
        irq = acpi_dev_gpio_irq_get(ACPI_COMPANION(&pdev->dev), index);
        if (irq > 0 || irq == -EPROBE_DEFER) return irq;
    }
    return -ENXIO;
}
EXPORT_SYMBOL(platform_get_irq_optional);

int platform_get_irq(struct platform_device *pdev, unsigned int index)
{
    return platform_get_irq_optional(pdev, index);
}
EXPORT_SYMBOL(platform_get_irq);

int platform_get_irq_byname_optional(struct platform_device *pdev, const char *name)
{
    return resource_irq(platform_get_resource_byname(pdev, IORESOURCE_IRQ, name));
}
EXPORT_SYMBOL(platform_get_irq_byname_optional);

int platform_get_irq_byname(struct platform_device *pdev, const char *name)
{
    return platform_get_irq_byname_optional(pdev, name);
}
EXPORT_SYMBOL(platform_get_irq_byname);

int platform_irq_count(struct platform_device *pdev)
{
    int count = 0;
    while (platform_get_irq_optional(pdev, count) >= 0)
        ++count;
    return count;
}
EXPORT_SYMBOL(platform_irq_count);
