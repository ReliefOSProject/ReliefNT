/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include "spi-pxa2xx.h"

static bool pxa2xx_spi_idma_filter(struct dma_chan *chan, void *parent)
{
    return chan->device->dev == parent;
}

static int pxa2xx_spi_init_ssp(struct platform_device *pdev, struct ssp_device *ssp,
                              enum pxa_ssp_type type)
{
    struct resource *res;
    struct device *dev = &pdev->dev;
    ssp->mmio_base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
    if (IS_ERR(ssp->mmio_base)) return PTR_ERR(ssp->mmio_base);
    if (resource_size(res) < SSIRF + sizeof(u32)) return -EINVAL;
    ssp->phys_base = res->start;
    ssp->dev = dev;
    ssp->type = type;
    ssp->irq = platform_get_irq(pdev, 0);
    if (ssp->irq < 0) return ssp->irq;
    ssp->clk = devm_clk_get(dev, NULL);
    if (IS_ERR(ssp->clk)) return PTR_ERR(ssp->clk);
    ssp->port_id = -1;
#ifdef CONFIG_ACPI
    u64 uid;
    if (!acpi_dev_uid_to_integer(ACPI_COMPANION(dev), &uid) && uid <= 0x7fff)
        ssp->port_id = uid;
#endif
    return 0;
}

static int pxa2xx_spi_platform_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    struct pxa2xx_spi_controller *info = dev_get_platdata(dev);
    if (!info) {
        u32 type = (uintptr_t)device_get_match_data(dev), num_cs = 1;
        device_property_read_u32(dev, "intel,spi-pxa2xx-type", &type);
        if (type <= SSP_UNDEFINED || type >= SSP_MAX) return -EINVAL;
        device_property_read_u32(dev, "num-cs", &num_cs);
        if (!num_cs || num_cs > 255) return -EINVAL;
        info = devm_kzalloc(dev, sizeof(*info), GFP_KERNEL);
        if (!info) return -ENOMEM;
        info->num_chipselect = num_cs;
        info->is_target = device_property_read_bool(dev, "spi-slave");
        info->enable_dma = true;
        info->dma_burst_size = 1;
        if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "lpss_priv")) {
            info->dma_filter = pxa2xx_spi_idma_filter;
            info->tx_param = info->rx_param = dev->parent;
        }
        int ret = pxa2xx_spi_init_ssp(pdev, &info->ssp, type);
        if (ret) return ret;
    }
    return pxa2xx_spi_probe(dev, &info->ssp, info);
}

static void pxa2xx_spi_platform_remove(struct platform_device *pdev)
{
    pxa2xx_spi_remove(&pdev->dev);
}

static const struct acpi_device_id pxa2xx_spi_acpi_match[] = {
    { .id = "80860F0E", .driver_data = LPSS_BYT_SSP },
    { .id = "8086228E", .driver_data = LPSS_BSW_SSP },
    { .id = "INT33C0", .driver_data = LPSS_LPT_SSP },
    { .id = "INT33C1", .driver_data = LPSS_LPT_SSP },
    { .id = "INT3430", .driver_data = LPSS_LPT_SSP },
    { .id = "INT3431", .driver_data = LPSS_LPT_SSP },
    {}
};
MODULE_DEVICE_TABLE(acpi, pxa2xx_spi_acpi_match);

static struct platform_driver pxa2xx_spi_driver = {
    .probe = pxa2xx_spi_platform_probe, .remove = pxa2xx_spi_platform_remove,
    .driver = {
        .name = "pxa2xx-spi", .pm = pm_ptr(&pxa2xx_spi_pm_ops),
        .acpi_match_table = pxa2xx_spi_acpi_match,
    },
};
module_platform_driver(pxa2xx_spi_driver);
