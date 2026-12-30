/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk.h>
#include <linux/slab.h>
#include <linux/export.h>
#include "internal.h"

struct regmap_mmio_context {
    void __iomem *regs;
    struct clk *clk;
    unsigned int width;
    bool io_port, relaxed, swap;
};

static unsigned int mmio_value(struct regmap_mmio_context *ctx, unsigned int value)
{
    if (ctx->swap) {
        if (ctx->width == 2)
            return __builtin_bswap16(value);
        if (ctx->width == 4)
            return __builtin_bswap32(value);
    }
    return value;
}

static int regmap_mmio_read(void *context, unsigned int reg, unsigned int *val)
{
    struct regmap_mmio_context *ctx = context;
    void __iomem *p = ctx->regs + reg;
    unsigned int v;
    int ret = ctx->clk ? clk_enable(ctx->clk) : 0;
    if (ret)
        return ret;
    switch (ctx->width) {
    case 1:
        v = ctx->io_port ? ioread8(p) : ctx->relaxed ? readb_relaxed(p) : readb(p);
        break;
    case 2:
        v = ctx->io_port ? ioread16(p) : ctx->relaxed ? readw_relaxed(p) : readw(p);
        break;
    default:
        v = ctx->io_port ? ioread32(p) : ctx->relaxed ? readl_relaxed(p) : readl(p);
        break;
    }
    *val = mmio_value(ctx, v);
    if (ctx->clk)
        clk_disable(ctx->clk);
    return 0;
}

static int regmap_mmio_write(void *context, unsigned int reg, unsigned int val)
{
    struct regmap_mmio_context *ctx = context;
    void __iomem *p = ctx->regs + reg;
    int ret = ctx->clk ? clk_enable(ctx->clk) : 0;
    if (ret)
        return ret;
    val = mmio_value(ctx, val);
    if (ctx->io_port) {
        if (ctx->width == 1)
            iowrite8(val, p);
        else if (ctx->width == 2)
            iowrite16(val, p);
        else
            iowrite32(val, p);
    } else if (ctx->relaxed) {
        if (ctx->width == 1)
            writeb_relaxed(val, p);
        else if (ctx->width == 2)
            writew_relaxed(val, p);
        else
            writel_relaxed(val, p);
    } else {
        if (ctx->width == 1)
            writeb(val, p);
        else if (ctx->width == 2)
            writew(val, p);
        else
            writel(val, p);
    }
    if (ctx->clk)
        clk_disable(ctx->clk);
    return 0;
}

static void regmap_mmio_free_context(void *data)
{
    struct regmap_mmio_context *ctx = data;
    if (ctx->clk) {
        clk_unprepare(ctx->clk);
        clk_put(ctx->clk);
    }
    kfree(ctx);
}

static const struct regmap_bus regmap_mmio = {
    .fast_io = true,
    .reg_read = regmap_mmio_read,
    .reg_write = regmap_mmio_write,
    .free_context = regmap_mmio_free_context,
    .val_format_endian_default = REGMAP_ENDIAN_LITTLE,
};

static struct regmap *mmio_init(struct device *dev, const char *id, void __iomem *regs,
                                const struct regmap_config *cfg, struct lock_class_key *key,
                                const char *name, bool managed)
{
    struct regmap_mmio_context *ctx;
    struct regmap *map;
    if (!regs || !cfg || cfg->pad_bits ||
        (cfg->val_bits != 8 && cfg->val_bits != 16 && cfg->val_bits != 32) ||
        (cfg->reg_stride && cfg->reg_stride < cfg->val_bits / 8) ||
        (cfg->io_port && cfg->use_relaxed_mmio))
        return ERR_PTR(-EINVAL);
    ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
    if (!ctx)
        return ERR_PTR(-ENOMEM);
    ctx->regs = regs;
    ctx->width = cfg->val_bits / 8;
    ctx->io_port = cfg->io_port;
    ctx->relaxed = cfg->use_relaxed_mmio;
    ctx->swap = regmap_get_val_endian(dev, &regmap_mmio, cfg) == REGMAP_ENDIAN_BIG;
    if (id) {
        struct clk *clk = clk_get(dev, id);
        if (IS_ERR(clk)) {
            kfree(ctx);
            return ERR_CAST(clk);
        }
        int ret = clk_prepare(clk);
        if (ret) {
            clk_put(clk);
            kfree(ctx);
            return ERR_PTR(ret);
        }
        ctx->clk = clk;
    }
    map = (managed ? __devm_regmap_init : __regmap_init)(dev, &regmap_mmio, ctx, cfg, key, name);
    if (IS_ERR(map))
        regmap_mmio_free_context(ctx);
    return map;
}

struct regmap *__regmap_init_mmio_clk(struct device *dev, const char *id, void __iomem *regs,
                                      const struct regmap_config *cfg, struct lock_class_key *key,
                                      const char *name)
{
    return mmio_init(dev, id, regs, cfg, key, name, false);
}
EXPORT_SYMBOL_GPL(__regmap_init_mmio_clk);

struct regmap *__devm_regmap_init_mmio_clk(struct device *dev, const char *id, void __iomem *regs,
                                           const struct regmap_config *cfg, struct lock_class_key *key,
                                           const char *name)
{
    return mmio_init(dev, id, regs, cfg, key, name, true);
}
EXPORT_SYMBOL_GPL(__devm_regmap_init_mmio_clk);
