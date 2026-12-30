/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/export.h>

void clk_bulk_put(int num, struct clk_bulk_data *clks)
{
    while (num > 0) {
        --num;
        clk_put(clks[num].clk);
        clks[num].clk = NULL;
    }
}
EXPORT_SYMBOL_GPL(clk_bulk_put);

static int clk_bulk_acquire(struct device *dev, int num, struct clk_bulk_data *clks, bool optional)
{
    for (int i = 0; i < num; ++i) {
        struct clk *clk = optional ? clk_get_optional(dev, clks[i].id) : clk_get(dev, clks[i].id);
        if (IS_ERR(clk)) {
            clk_bulk_put(i, clks);
            return PTR_ERR(clk);
        }
        clks[i].clk = clk;
    }
    return 0;
}

int clk_bulk_get(struct device *dev, int num, struct clk_bulk_data *clks)
{
    return clk_bulk_acquire(dev, num, clks, false);
}
EXPORT_SYMBOL_GPL(clk_bulk_get);

int clk_bulk_get_optional(struct device *dev, int num, struct clk_bulk_data *clks)
{
    return clk_bulk_acquire(dev, num, clks, true);
}
EXPORT_SYMBOL_GPL(clk_bulk_get_optional);

struct clk_bulk_devres {
    struct clk_bulk_data *clks;
    int num;
};

static void devm_clk_bulk_release(struct device *dev, void *data)
{
    (void)dev;
    struct clk_bulk_devres *res = data;
    clk_bulk_put(res->num, res->clks);
}

static int devm_clk_bulk_acquire(struct device *dev, int num, struct clk_bulk_data *clks, bool optional)
{
    struct clk_bulk_devres *res = devres_alloc(devm_clk_bulk_release, sizeof(*res), GFP_KERNEL);
    if (!res) return -ENOMEM;
    int ret = clk_bulk_acquire(dev, num, clks, optional);
    if (ret) {
        devres_free(res);
        return ret;
    }
    res->num = num;
    res->clks = clks;
    devres_add(dev, res);
    return 0;
}

int devm_clk_bulk_get(struct device *dev, int num, struct clk_bulk_data *clks)
{
    return devm_clk_bulk_acquire(dev, num, clks, false);
}
EXPORT_SYMBOL_GPL(devm_clk_bulk_get);

int devm_clk_bulk_get_optional(struct device *dev, int num, struct clk_bulk_data *clks)
{
    return devm_clk_bulk_acquire(dev, num, clks, true);
}
EXPORT_SYMBOL_GPL(devm_clk_bulk_get_optional);

void clk_bulk_unprepare(int num, const struct clk_bulk_data *clks)
{
    while (num > 0) clk_unprepare(clks[--num].clk);
}
EXPORT_SYMBOL_GPL(clk_bulk_unprepare);

int clk_bulk_prepare(int num, const struct clk_bulk_data *clks)
{
    for (int i = 0; i < num; ++i) {
        int ret = clk_prepare(clks[i].clk);
        if (ret) {
            clk_bulk_unprepare(i, clks);
            return ret;
        }
    }
    return 0;
}
EXPORT_SYMBOL_GPL(clk_bulk_prepare);

void clk_bulk_disable(int num, const struct clk_bulk_data *clks)
{
    while (num > 0) clk_disable(clks[--num].clk);
}
EXPORT_SYMBOL_GPL(clk_bulk_disable);

int clk_bulk_enable(int num, const struct clk_bulk_data *clks)
{
    for (int i = 0; i < num; ++i) {
        int ret = clk_enable(clks[i].clk);
        if (ret) {
            clk_bulk_disable(i, clks);
            return ret;
        }
    }
    return 0;
}
EXPORT_SYMBOL_GPL(clk_bulk_enable);
