/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/slab.h>

static unsigned long clk_fixed_rate_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
    (void)parent_rate;
    return to_clk_fixed_rate(hw)->fixed_rate;
}

static unsigned long clk_fixed_rate_recalc_accuracy(struct clk_hw *hw, unsigned long parent_accuracy)
{
    struct clk_fixed_rate *fixed = to_clk_fixed_rate(hw);
    return fixed->flags & CLK_FIXED_RATE_PARENT_ACCURACY ? parent_accuracy : fixed->fixed_accuracy;
}

const struct clk_ops clk_fixed_rate_ops = {
    .recalc_rate = clk_fixed_rate_recalc_rate,
    .recalc_accuracy = clk_fixed_rate_recalc_accuracy,
};
EXPORT_SYMBOL_GPL(clk_fixed_rate_ops);

struct clk_hw *clk_hw_register_fixed_rate(struct device *dev, const char *name, const char *parent,
                                          unsigned long flags, unsigned long rate)
{
    struct clk_fixed_rate *fixed = kzalloc(sizeof(*fixed), GFP_KERNEL);
    if (!fixed) return ERR_PTR(-ENOMEM);
    struct clk_init_data init = {
        .name = name, .ops = &clk_fixed_rate_ops, .flags = flags,
        .parent_names = parent ? &parent : NULL, .num_parents = !!parent,
    };
    fixed->fixed_rate = rate;
    fixed->hw.init = &init;
    int ret = clk_hw_register(dev, &fixed->hw);
    if (ret) {
        kfree(fixed);
        return ERR_PTR(ret);
    }
    return &fixed->hw;
}
EXPORT_SYMBOL_GPL(clk_hw_register_fixed_rate);

struct clk *clk_register_fixed_rate(struct device *dev, const char *name, const char *parent,
                                     unsigned long flags, unsigned long rate)
{
    struct clk_hw *hw = clk_hw_register_fixed_rate(dev, name, parent, flags, rate);
    return IS_ERR(hw) ? ERR_PTR(PTR_ERR(hw)) : hw->clk;
}
EXPORT_SYMBOL_GPL(clk_register_fixed_rate);

void clk_hw_unregister_fixed_rate(struct clk_hw *hw)
{
    if (IS_ERR_OR_NULL(hw)) return;
    clk_hw_unregister(hw);
    kfree(to_clk_fixed_rate(hw));
}
EXPORT_SYMBOL_GPL(clk_hw_unregister_fixed_rate);

void clk_unregister_fixed_rate(struct clk *clk)
{
    if (!IS_ERR_OR_NULL(clk)) clk_hw_unregister_fixed_rate(__clk_get_hw(clk));
}
EXPORT_SYMBOL_GPL(clk_unregister_fixed_rate);

static void devm_clk_fixed_rate_release(void *data) { clk_hw_unregister_fixed_rate(data); }

struct clk_hw *devm_clk_hw_register_fixed_rate(struct device *dev, const char *name,
                                               const char *parent, unsigned long flags,
                                               unsigned long rate)
{
    struct clk_hw *hw = clk_hw_register_fixed_rate(dev, name, parent, flags, rate);
    if (IS_ERR(hw)) return hw;
    int ret = devm_add_action_or_reset(dev, devm_clk_fixed_rate_release, hw);
    return ret ? ERR_PTR(ret) : hw;
}
EXPORT_SYMBOL_GPL(devm_clk_hw_register_fixed_rate);
