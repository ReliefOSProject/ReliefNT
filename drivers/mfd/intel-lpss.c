/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk-provider.h>
#include <linux/clkdev.h>
#include <linux/idr.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/mfd/core.h>
#include <linux/printk.h>
#include <linux/sprintf.h>
#include "intel-lpss.h"

#define LPSS_PRIV_OFFSET 0x200
#define LPSS_PRIV_SIZE 0x100
#define LPSS_PRIV_RESETS 0x04
#define LPSS_PRIV_SSP_REG 0x20
#define LPSS_PRIV_SSP_REG_DIS_DMA_FIN BIT(0)
#define LPSS_PRIV_REMAP_ADDR 0x40
#define LPSS_PRIV_CAPS 0xfc
#define LPSS_PRIV_CAPS_NO_IDMA BIT(8)
#define LPSS_PRIV_CAPS_TYPE_MASK GENMASK(7, 4)

enum intel_lpss_dev_type { LPSS_DEV_I2C, LPSS_DEV_UART, LPSS_DEV_SPI };
static const char *const intel_lpss_names[] = {
    [LPSS_DEV_I2C] = "i2c_designware",
    [LPSS_DEV_UART] = "dw-apb-uart",
    [LPSS_DEV_SPI] = "pxa2xx-spi",
};

static DEFINE_IDA(intel_lpss_devid_ida);
struct intel_lpss {
    struct device *dev;
    const struct intel_lpss_platform_info *info;
    int devid;
    enum intel_lpss_dev_type type;
    u32 caps;
    void __iomem *priv;
    struct mfd_cell *cell;
    struct clk_lookup *clock;
    spinlock_t clk_lock;
    struct clk *clk, *gate, *divider, *update;
};

static const struct resource intel_lpss_dev_resources[] = {
    DEFINE_RES_MEM_NAMED(0, LPSS_PRIV_OFFSET, "lpss_dev"),
    DEFINE_RES_MEM_NAMED(LPSS_PRIV_OFFSET, LPSS_PRIV_SIZE, "lpss_priv"),
    DEFINE_RES_IRQ(0),
};
static const struct resource intel_lpss_idma64_resources[] = {
    DEFINE_RES_MEM(0x800, 0x800), DEFINE_RES_IRQ(0),
};
static const struct mfd_cell intel_lpss_idma64_cell = {
    .name = "idma64", .num_resources = ARRAY_SIZE(intel_lpss_idma64_resources),
    .resources = intel_lpss_idma64_resources,
};

static void intel_lpss_unregister_clock(struct intel_lpss *lpss)
{
    if (lpss->clock) clkdev_drop(lpss->clock);
    clk_unregister_gate(lpss->update);
    if (!IS_ERR_OR_NULL(lpss->divider))
        clk_hw_unregister_fractional_divider(__clk_get_hw(lpss->divider));
    clk_unregister_gate(lpss->gate);
    clk_unregister_fixed_rate(lpss->clk);
}

static int intel_lpss_register_clock_divider(struct intel_lpss *lpss, const char *devname)
{
    char name[64];
    spin_lock_init(&lpss->clk_lock);
    snprintf(name, sizeof(name), "%s-enable", devname);
    lpss->gate = clk_register_gate(NULL, name, __clk_get_name(lpss->clk), 0,
                                  lpss->priv, 0, 0, &lpss->clk_lock);
    if (IS_ERR(lpss->gate)) return PTR_ERR(lpss->gate);

    snprintf(name, sizeof(name), "%s-div", devname);
    lpss->divider = clk_register_fractional_divider(NULL, name, __clk_get_name(lpss->gate),
            0, lpss->priv, 1, 15, 16, 15, CLK_FRAC_DIVIDER_POWER_OF_TWO_PS, &lpss->clk_lock);
    if (IS_ERR(lpss->divider)) return PTR_ERR(lpss->divider);
    if (lpss->info->quirks & QUIRK_CLOCK_DIVIDER_UNITY) {
        int ret = clk_set_rate(lpss->divider, lpss->info->clk_rate);
        if (ret) return ret;
    }
    snprintf(name, sizeof(name), "%s-update", devname);
    lpss->update = clk_register_gate(NULL, name, __clk_get_name(lpss->divider),
            CLK_SET_RATE_PARENT, lpss->priv, 31, 0, &lpss->clk_lock);
    return PTR_ERR_OR_ZERO(lpss->update);
}

static int intel_lpss_register_clock(struct intel_lpss *lpss)
{
    char devname[48];
    const struct intel_lpss_platform_info *info = lpss->info;
    if (!info->clk_rate) return 0;
    lpss->clk = clk_register_fixed_rate(NULL, dev_name(lpss->dev), NULL, 0, info->clk_rate);
    if (IS_ERR(lpss->clk)) return PTR_ERR(lpss->clk);
    snprintf(devname, sizeof(devname), "%s.%d", lpss->cell->name, lpss->devid);
    if (lpss->type != LPSS_DEV_I2C) {
        int ret = intel_lpss_register_clock_divider(lpss, devname);
        if (ret) return ret;
    }
    lpss->clock = clkdev_create(lpss->update ?: lpss->clk, info->clk_con_id, "%s", devname);
    return lpss->clock ? 0 : -ENOMEM;
}

static bool intel_lpss_has_idma(const struct intel_lpss *lpss)
{
    return !(lpss->caps & LPSS_PRIV_CAPS_NO_IDMA);
}

static void intel_lpss_init_dev(struct intel_lpss *lpss)
{
    resource_size_t base = lpss->info->mem->start;
    writel(0, lpss->priv + LPSS_PRIV_RESETS);
    writel(GENMASK(2, 0), lpss->priv + LPSS_PRIV_RESETS);
    lo_hi_writeq(base, lpss->priv + LPSS_PRIV_REMAP_ADDR);
    if (lpss->type == LPSS_DEV_SPI && intel_lpss_has_idma(lpss))
        writel(LPSS_PRIV_SSP_REG_DIS_DMA_FIN, lpss->priv + LPSS_PRIV_SSP_REG);
}

static void intel_lpss_reset(void *data)
{
    struct intel_lpss *lpss = data;
    writel(0, lpss->priv + LPSS_PRIV_RESETS);
    readl(lpss->priv + LPSS_PRIV_RESETS);
}

/** @brief Instantiate the LPSS function and its optional DMA engine.
 * The functional child owns its platform resources and probes independently.
 */
int intel_lpss_probe(struct device *dev, const struct intel_lpss_platform_info *info)
{
    if (!info || !info->mem || resource_type(info->mem) != IORESOURCE_MEM ||
        info->mem->end < info->mem->start || resource_size(info->mem) < LPSS_PRIV_OFFSET + LPSS_PRIV_SIZE)
        return -EINVAL;
    if (info->irq <= 0) return info->irq ? info->irq : -EINVAL;
    struct intel_lpss *lpss = devm_kzalloc(dev, sizeof(*lpss), GFP_KERNEL);
    if (!lpss) return -ENOMEM;
    lpss->dev = dev;
    lpss->info = info;
    lpss->priv = devm_ioremap_uc(dev, info->mem->start + LPSS_PRIV_OFFSET, LPSS_PRIV_SIZE);
    if (!lpss->priv) return -ENOMEM;
    lpss->caps = readl(lpss->priv + LPSS_PRIV_CAPS);
    lpss->type = (lpss->caps & LPSS_PRIV_CAPS_TYPE_MASK) >> 4;
    if (lpss->type >= ARRAY_SIZE(intel_lpss_names)) return -ENODEV;
    lpss->cell = devm_kzalloc(dev, sizeof(*lpss->cell), GFP_KERNEL);
    if (!lpss->cell) return -ENOMEM;
    *lpss->cell = (struct mfd_cell) {
        .name = intel_lpss_names[lpss->type],
        .resources = intel_lpss_dev_resources,
        .num_resources = ARRAY_SIZE(intel_lpss_dev_resources),
        .swnode = info->swnode,
        .ignore_resource_conflicts = info->quirks & QUIRK_IGNORE_RESOURCE_CONFLICTS,
    };
    intel_lpss_init_dev(lpss);
    int ret = devm_add_action_or_reset(dev, intel_lpss_reset, lpss);
    if (ret) return ret;
    lpss->devid = ida_alloc(&intel_lpss_devid_ida, GFP_KERNEL);
    if (lpss->devid < 0) return lpss->devid;
    ret = intel_lpss_register_clock(lpss);
    if (ret) goto unregister_clock;
    dev_set_drvdata(dev, lpss);
    if (intel_lpss_has_idma(lpss)) {
        ret = mfd_add_devices(dev, lpss->devid, &intel_lpss_idma64_cell, 1, info->mem, info->irq, NULL);
        if (ret) dev_warn(dev, "iDMA unavailable, using PIO (%d)\n", ret);
    }
    ret = mfd_add_devices(dev, lpss->devid, lpss->cell, 1, info->mem, info->irq, NULL);
    if (!ret) return 0;
    mfd_remove_devices(dev);
    dev_set_drvdata(dev, NULL);
unregister_clock:
    intel_lpss_unregister_clock(lpss);
    ida_free(&intel_lpss_devid_ida, lpss->devid);
    return ret;
}
EXPORT_SYMBOL_GPL(intel_lpss_probe);

void intel_lpss_remove(struct device *dev)
{
    struct intel_lpss *lpss = dev_get_drvdata(dev);
    mfd_remove_devices(dev);
    intel_lpss_unregister_clock(lpss);
    ida_free(&intel_lpss_devid_ida, lpss->devid);
    dev_set_drvdata(dev, NULL);
}
EXPORT_SYMBOL_GPL(intel_lpss_remove);
