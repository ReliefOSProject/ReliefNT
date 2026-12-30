/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk-provider.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/slab.h>

static u32 clk_gate_read(struct clk_gate *gate)
{
    u32 value = readl(gate->reg);
    return gate->flags & CLK_GATE_BIG_ENDIAN ? __builtin_bswap32(value) : value;
}

static void clk_gate_set(struct clk_hw *hw, bool enabled)
{
    struct clk_gate *gate = to_clk_gate(hw);
    unsigned long flags = 0;
    if (gate->lock) spin_lock_irqsave(gate->lock, flags);
    u32 mask = BIT(gate->bit_idx);
    u32 value = gate->flags & CLK_GATE_HIWORD_MASK ? mask << 16 : clk_gate_read(gate) & ~mask;
    if (enabled != !!(gate->flags & CLK_GATE_SET_TO_DISABLE)) value |= mask;
    writel(gate->flags & CLK_GATE_BIG_ENDIAN ? __builtin_bswap32(value) : value, gate->reg);
    if (gate->lock) spin_unlock_irqrestore(gate->lock, flags);
}

static int clk_gate_enable(struct clk_hw *hw) { clk_gate_set(hw, true); return 0; }
static void clk_gate_disable(struct clk_hw *hw) { clk_gate_set(hw, false); }
static int clk_gate_is_enabled(struct clk_hw *hw)
{
    struct clk_gate *gate = to_clk_gate(hw);
    return !!(clk_gate_read(gate) & BIT(gate->bit_idx)) != !!(gate->flags & CLK_GATE_SET_TO_DISABLE);
}

const struct clk_ops clk_gate_ops = {
    .enable = clk_gate_enable, .disable = clk_gate_disable, .is_enabled = clk_gate_is_enabled,
};
EXPORT_SYMBOL_GPL(clk_gate_ops);

struct clk_hw *clk_hw_register_gate(struct device *dev, const char *name, const char *parent,
                                     unsigned long flags, void __iomem *reg, u8 bit, u8 gate_flags,
                                     spinlock_t *lock)
{
    if (!reg || bit >= (gate_flags & CLK_GATE_HIWORD_MASK ? 16 : 32)) return ERR_PTR(-EINVAL);
    struct clk_gate *gate = kzalloc(sizeof(*gate), GFP_KERNEL);
    if (!gate) return ERR_PTR(-ENOMEM);
    struct clk_init_data init = {
        .name = name, .ops = &clk_gate_ops, .flags = flags,
        .num_parents = !!parent, .parent_names = parent ? &parent : NULL,
    };
    gate->reg = reg;
    gate->bit_idx = bit;
    gate->flags = gate_flags;
    gate->lock = lock;
    gate->hw.init = &init;
    int ret = clk_hw_register(dev, &gate->hw);
    if (ret) {
        kfree(gate);
        return ERR_PTR(ret);
    }
    return &gate->hw;
}
EXPORT_SYMBOL_GPL(clk_hw_register_gate);

struct clk *clk_register_gate(struct device *dev, const char *name, const char *parent,
                              unsigned long flags, void __iomem *reg, u8 bit, u8 gate_flags,
                              spinlock_t *lock)
{
    struct clk_hw *hw = clk_hw_register_gate(dev, name, parent, flags, reg, bit, gate_flags, lock);
    return IS_ERR(hw) ? ERR_PTR(PTR_ERR(hw)) : hw->clk;
}
EXPORT_SYMBOL_GPL(clk_register_gate);

void clk_hw_unregister_gate(struct clk_hw *hw)
{
    if (IS_ERR_OR_NULL(hw)) return;
    clk_hw_unregister(hw);
    kfree(to_clk_gate(hw));
}
EXPORT_SYMBOL_GPL(clk_hw_unregister_gate);

void clk_unregister_gate(struct clk *clk)
{
    if (!IS_ERR_OR_NULL(clk)) clk_hw_unregister_gate(__clk_get_hw(clk));
}
EXPORT_SYMBOL_GPL(clk_unregister_gate);
