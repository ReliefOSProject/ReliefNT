/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/platform_device.h>
#include <linux/property.h>
#include "i2c-designware-core.h"

static u32 i2c_dw_get_clk_rate_khz(struct dw_i2c_dev *dev)
{
    return dev->clk ? clk_get_rate(dev->clk) / 1000 : 0;
}

static int dw_i2c_plat_probe(struct platform_device *pdev)
{
    struct device *device = &pdev->dev;
    struct resource *mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!mem || mem->end < mem->start || resource_size(mem) < DW_IC_COMP_TYPE + 4)
        return -EINVAL;
    struct dw_i2c_dev *dev = devm_kzalloc(device, sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;
    dev->dev = device;
    dev->flags = (uintptr_t)device_get_match_data(device);
    dev->base = devm_platform_ioremap_resource(pdev, 0);
    if (IS_ERR(dev->base))
        return PTR_ERR(dev->base);
    dev->irq = platform_get_irq_optional(pdev, 0);
    if (dev->irq == -ENXIO)
        dev->flags |= ACCESS_POLLING;
    else if (dev->irq < 0)
        return dev->irq;
    platform_set_drvdata(pdev, dev);
    int ret = i2c_dw_fw_parse_and_configure(dev);
    if (ret)
        return dev_err_probe(device, ret, "unsupported I2C timing\n");
    dev->pclk = devm_clk_get_optional(device, "pclk");
    if (IS_ERR(dev->pclk))
        return dev_err_probe(device, PTR_ERR(dev->pclk), "failed to enable APB clock\n");
    dev->clk = devm_clk_get_optional(device, NULL);
    if (IS_ERR(dev->clk))
        return dev_err_probe(device, PTR_ERR(dev->clk), "failed to enable I2C clock\n");
    dev->get_clk_rate_khz = i2c_dw_get_clk_rate_khz;
    ret = i2c_dw_prepare_clk(dev, true);
    if (ret) return ret;
    ret = i2c_dw_init_regmap(dev);
    if (ret) goto clocks;
    dev->adapter.nr = -1;
    dev_pm_set_driver_flags(device, DPM_FLAG_SMART_PREPARE |
                            ((dev->flags & ACCESS_NO_IRQ_SUSPEND) ? 0 : DPM_FLAG_SMART_SUSPEND));
    device_enable_async_suspend(device);
    pm_runtime_set_autosuspend_delay(device, 1000);
    pm_runtime_use_autosuspend(device);
    ret = pm_runtime_set_active(device);
    if (ret) goto autosuspend;
    if (dev->shared_with_punit) pm_runtime_get_noresume(device);
    pm_runtime_enable(device);
    ret = i2c_dw_probe_master(dev);
    if (!ret) return 0;
    pm_runtime_disable(device);
    if (dev->shared_with_punit) pm_runtime_put_noidle(device);
    if (!pm_runtime_status_suspended(device)) i2c_dw_disable(dev);
autosuspend:
    pm_runtime_dont_use_autosuspend(device);
    if (pm_runtime_status_suspended(device) && dev->init) return ret;
clocks:
    i2c_dw_prepare_clk(dev, false);
    return ret;
}

static void dw_i2c_plat_remove(struct platform_device *pdev)
{
    struct device *device = &pdev->dev;
    struct dw_i2c_dev *dev = platform_get_drvdata(pdev);
    int ret = pm_runtime_get_sync(device);
    i2c_del_adapter(&dev->adapter);
    if (ret >= 0) i2c_dw_disable(dev);
    pm_runtime_dont_use_autosuspend(device);
    pm_runtime_put_sync(device);
    pm_runtime_disable(device);
    if (dev->shared_with_punit) pm_runtime_put_noidle(device);
    if (dev->shared_with_punit || !pm_runtime_status_suspended(device))
        i2c_dw_prepare_clk(dev, false);
}

static const struct acpi_device_id dw_i2c_acpi_match[] = {
    { .id = "80860F41", .driver_data = ACCESS_NO_IRQ_SUSPEND },
    { .id = "808622C1", .driver_data = ACCESS_NO_IRQ_SUSPEND },
    { .id = "AMD0010", .driver_data = ACCESS_INTR_MASK },
    { .id = "AMDI0010", .driver_data = ACCESS_INTR_MASK },
    { .id = "AMDI0510" }, { .id = "APMC0D0F" },
    { .id = "HISI02A1" }, { .id = "HISI02A2" }, { .id = "HISI02A3" },
    { .id = "HYGO0010", .driver_data = ACCESS_INTR_MASK },
    { .id = "INT33C2" }, { .id = "INT33C3" }, { .id = "INT3432" },
    { .id = "INT3433" }, { .id = "INTC10EF" }, {}
};
MODULE_DEVICE_TABLE(acpi, dw_i2c_acpi_match);

static struct platform_driver dw_i2c_driver = {
    .driver = { .name = "i2c_designware", .acpi_match_table = dw_i2c_acpi_match,
                .pm = pm_ptr(&i2c_dw_dev_pm_ops) },
    .probe = dw_i2c_plat_probe,
    .remove = dw_i2c_plat_remove,
};
module_platform_driver(dw_i2c_driver);
