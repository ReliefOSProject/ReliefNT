/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk-provider.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/rational.h>
#include <linux/slab.h>

static u32 fd_value(const struct clk_fractional_divider *fd, u32 value)
{
    return fd->flags & CLK_FRAC_DIVIDER_BIG_ENDIAN ? __builtin_bswap32(value) : value;
}

static unsigned long fd_rate(struct clk_hw *hw, unsigned long parent)
{
    struct clk_fractional_divider *fd = to_clk_fd(hw);
    unsigned long flags = 0;
    if (fd->lock) spin_lock_irqsave(fd->lock, flags);
    u32 value = fd_value(fd, readl(fd->reg));
    if (fd->lock) spin_unlock_irqrestore(fd->lock, flags);
    unsigned long m = (value >> fd->mshift) & (BIT(fd->mwidth) - 1);
    unsigned long n = (value >> fd->nshift) & (BIT(fd->nwidth) - 1);
    if (fd->flags & CLK_FRAC_DIVIDER_ZERO_BASED) { ++m; ++n; }
    return m && n ? parent * m / n : parent;
}

static void choose_ratio(struct clk_fractional_divider *fd, unsigned long rate, unsigned long parent,
                         unsigned long *m, unsigned long *n)
{
    unsigned int bias = !(fd->flags & CLK_FRAC_DIVIDER_ZERO_BASED);
    rational_best_approximation(rate, parent, BIT(fd->mwidth) - bias, BIT(fd->nwidth) - bias, m, n);
}

void clk_fractional_divider_general_approximation(struct clk_hw *hw, unsigned long rate,
        unsigned long *parent_rate, unsigned long *m, unsigned long *n)
{
    struct clk_fractional_divider *fd = to_clk_fd(hw);
    if ((fd->flags & CLK_FRAC_DIVIDER_POWER_OF_TWO_PS) && rate && rate < *parent_rate) {
        unsigned long scale = *parent_rate / rate - 1;
        while (scale >= BIT(fd->nwidth)) {
            rate *= 2;
            scale >>= 1;
        }
    }
    choose_ratio(fd, rate, *parent_rate, m, n);
}
EXPORT_SYMBOL_GPL(clk_fractional_divider_general_approximation);

static long fd_round(struct clk_hw *hw, unsigned long rate, unsigned long *parent)
{
    struct clk_fractional_divider *fd = to_clk_fd(hw);
    if (!rate || !*parent || (rate >= *parent && !clk_hw_can_set_rate_parent(hw))) return *parent;
    unsigned long m, n;
    if (fd->approximation) fd->approximation(hw, rate, parent, &m, &n);
    else clk_fractional_divider_general_approximation(hw, rate, parent, &m, &n);
    return n ? *parent * m / n : *parent;
}

static int fd_set(struct clk_hw *hw, unsigned long rate, unsigned long parent)
{
    struct clk_fractional_divider *fd = to_clk_fd(hw);
    if (!rate || !parent) return -EINVAL;
    unsigned long m, n;
    choose_ratio(fd, rate, parent, &m, &n);
    if (!m || !n) return -ERANGE;
    if (fd->flags & CLK_FRAC_DIVIDER_ZERO_BASED) { --m; --n; }
    u32 mask = ((BIT(fd->mwidth) - 1) << fd->mshift) | ((BIT(fd->nwidth) - 1) << fd->nshift);
    unsigned long flags = 0;
    if (fd->lock) spin_lock_irqsave(fd->lock, flags);
    u32 value = fd_value(fd, readl(fd->reg));
    value = (value & ~mask) | (m << fd->mshift) | (n << fd->nshift);
    writel(fd_value(fd, value), fd->reg);
    if (fd->lock) spin_unlock_irqrestore(fd->lock, flags);
    return 0;
}

const struct clk_ops clk_fractional_divider_ops = {
    .recalc_rate = fd_rate, .round_rate = fd_round, .set_rate = fd_set,
};
EXPORT_SYMBOL_GPL(clk_fractional_divider_ops);

struct clk_hw *clk_hw_register_fractional_divider(struct device *dev, const char *name,
        const char *parent, unsigned long flags, void __iomem *reg, u8 mshift, u8 mwidth,
        u8 nshift, u8 nwidth, u8 divider_flags, spinlock_t *lock)
{
    if (!mwidth || !nwidth || mwidth + mshift > 32 || nwidth + nshift > 32 ||
        (mshift < nshift + nwidth && nshift < mshift + mwidth)) return ERR_PTR(-EINVAL);
    struct clk_fractional_divider *fd = kzalloc(sizeof(*fd), GFP_KERNEL);
    if (!fd) return ERR_PTR(-ENOMEM);
    struct clk_init_data init = {
        .name = name, .ops = &clk_fractional_divider_ops, .flags = flags,
        .parent_names = parent ? &parent : NULL, .num_parents = !!parent,
    };
    fd->reg = reg;
    fd->lock = lock;
    fd->mshift = mshift;
    fd->mwidth = mwidth;
    fd->nshift = nshift;
    fd->nwidth = nwidth;
    fd->flags = divider_flags;
    fd->hw.init = &init;
    int rc = clk_hw_register(dev, &fd->hw);
    if (rc) { kfree(fd); return ERR_PTR(rc); }
    return &fd->hw;
}
EXPORT_SYMBOL_GPL(clk_hw_register_fractional_divider);

struct clk *clk_register_fractional_divider(struct device *dev, const char *name,
        const char *parent, unsigned long flags, void __iomem *reg, u8 mshift, u8 mwidth,
        u8 nshift, u8 nwidth, u8 divider_flags, spinlock_t *lock)
{
    struct clk_hw *hw = clk_hw_register_fractional_divider(dev, name, parent, flags, reg,
                                        mshift, mwidth, nshift, nwidth, divider_flags, lock);
    return IS_ERR(hw) ? ERR_CAST(hw) : hw->clk;
}
EXPORT_SYMBOL_GPL(clk_register_fractional_divider);

void clk_hw_unregister_fractional_divider(struct clk_hw *hw)
{
    if (IS_ERR_OR_NULL(hw)) return;
    clk_hw_unregister(hw);
    kfree(to_clk_fd(hw));
}
EXPORT_SYMBOL_GPL(clk_hw_unregister_fractional_divider);
