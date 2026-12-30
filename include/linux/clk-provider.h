/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_CLK_PROVIDER_H
#define __LINUX_CLK_PROVIDER_H
#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/container_of.h>
#include <linux/spinlock.h>

#define CLK_SET_RATE_GATE BIT(0)
#define CLK_SET_PARENT_GATE BIT(1)
#define CLK_SET_RATE_PARENT BIT(2)
#define CLK_IGNORE_UNUSED BIT(3)
#define CLK_GET_RATE_NOCACHE BIT(6)
#define CLK_SET_RATE_NO_REPARENT BIT(7)
#define CLK_GET_ACCURACY_NOCACHE BIT(8)
#define CLK_IS_CRITICAL BIT(11)
struct clk_core;
struct clk_hw;
struct clk_rate_request {
    unsigned long rate, min_rate, max_rate, best_parent_rate;
    struct clk_hw *best_parent_hw;
};
struct clk_ops {
    int (*prepare)(struct clk_hw *);
    void (*unprepare)(struct clk_hw *);
    int (*is_prepared)(struct clk_hw *);
    void (*unprepare_unused)(struct clk_hw *);
    int (*enable)(struct clk_hw *);
    void (*disable)(struct clk_hw *);
    int (*is_enabled)(struct clk_hw *);
    void (*disable_unused)(struct clk_hw *);
    int (*save_context)(struct clk_hw *);
    void (*restore_context)(struct clk_hw *);
    unsigned long (*recalc_rate)(struct clk_hw *, unsigned long);
    long (*round_rate)(struct clk_hw *, unsigned long, unsigned long *);
    int (*determine_rate)(struct clk_hw *, struct clk_rate_request *);
    int (*set_parent)(struct clk_hw *, u8);
    u8 (*get_parent)(struct clk_hw *);
    int (*set_rate)(struct clk_hw *, unsigned long, unsigned long);
    int (*set_rate_and_parent)(struct clk_hw *, unsigned long, unsigned long, u8);
    unsigned long (*recalc_accuracy)(struct clk_hw *, unsigned long);
    int (*get_phase)(struct clk_hw *);
    int (*set_phase)(struct clk_hw *, int);
    int (*init)(struct clk_hw *);
    void (*terminate)(struct clk_hw *);
};
struct clk_parent_data {
    const struct clk_hw *hw;
    const char *fw_name;
    const char *name;
    int index;
};
struct clk_init_data {
    const char *name;
    const struct clk_ops *ops;
    const char *const *parent_names;
    const struct clk_parent_data *parent_data;
    const struct clk_hw **parent_hws;
    u8 num_parents;
    unsigned long flags;
};
struct clk_hw {
    struct clk_core *core;
    struct clk *clk;
    const struct clk_init_data *init;
};

#define CLK_HW_INIT(n, p, o, f) (&(const struct clk_init_data){ \
    .name = (n), .ops = (o), .flags = (f), .parent_names = (const char *[]) { (p) }, .num_parents = 1 })
#define CLK_HW_INIT_HW(n, p, o, f) (&(const struct clk_init_data){ \
    .name = (n), .ops = (o), .flags = (f), .parent_hws = (const struct clk_hw *[]) { (p) }, .num_parents = 1 })
#define CLK_HW_INIT_NO_PARENT(n, o, f) (&(const struct clk_init_data){ \
    .name = (n), .ops = (o), .flags = (f) })

struct clk *clk_register(struct device *dev, struct clk_hw *hw);
struct clk *devm_clk_register(struct device *dev, struct clk_hw *hw);
void clk_unregister(struct clk *clk);
int clk_hw_register(struct device *dev, struct clk_hw *hw);
int devm_clk_hw_register(struct device *dev, struct clk_hw *hw);
void clk_hw_unregister(struct clk_hw *hw);
void devm_clk_hw_unregister(struct device *dev, struct clk_hw *hw);
struct clk *clk_hw_get_clk(struct clk_hw *hw, const char *con_id);
struct clk_hw *__clk_get_hw(struct clk *clk);
const char *__clk_get_name(const struct clk *clk);
const char *clk_hw_get_name(const struct clk_hw *hw);
unsigned long clk_hw_get_rate(const struct clk_hw *hw);
unsigned long clk_hw_get_flags(const struct clk_hw *hw);
struct clk_hw *clk_hw_get_parent(const struct clk_hw *hw);
struct clk_hw *clk_hw_get_parent_by_index(const struct clk_hw *hw, unsigned int index);
unsigned int clk_hw_get_num_parents(const struct clk_hw *hw);
bool clk_hw_is_enabled(const struct clk_hw *hw);
bool clk_hw_is_prepared(const struct clk_hw *hw);
bool __clk_is_enabled(struct clk *clk);

struct clk_fixed_rate {
    struct clk_hw hw;
    unsigned long fixed_rate, fixed_accuracy, flags;
};
#define CLK_FIXED_RATE_PARENT_ACCURACY BIT(0)
#define to_clk_fixed_rate(h) container_of(h, struct clk_fixed_rate, hw)
extern const struct clk_ops clk_fixed_rate_ops;
struct clk *clk_register_fixed_rate(struct device *dev, const char *name, const char *parent_name,
                                     unsigned long flags, unsigned long rate);
struct clk_hw *clk_hw_register_fixed_rate(struct device *dev, const char *name, const char *parent_name,
                                          unsigned long flags, unsigned long rate);
struct clk_hw *devm_clk_hw_register_fixed_rate(struct device *dev, const char *name, const char *parent_name,
                                               unsigned long flags, unsigned long rate);
void clk_unregister_fixed_rate(struct clk *clk);
void clk_hw_unregister_fixed_rate(struct clk_hw *hw);

struct clk_gate {
    struct clk_hw hw;
    void __iomem *reg;
    u8 bit_idx, flags;
    spinlock_t *lock;
};
#define CLK_GATE_SET_TO_DISABLE BIT(0)
#define CLK_GATE_HIWORD_MASK BIT(1)
#define CLK_GATE_BIG_ENDIAN BIT(2)
#define to_clk_gate(h) container_of(h, struct clk_gate, hw)
extern const struct clk_ops clk_gate_ops;
struct clk *clk_register_gate(struct device *dev, const char *name, const char *parent_name,
                              unsigned long flags, void __iomem *reg, u8 bit_idx, u8 clk_gate_flags,
                              spinlock_t *lock);
struct clk_hw *clk_hw_register_gate(struct device *dev, const char *name, const char *parent_name,
                                     unsigned long flags, void __iomem *reg, u8 bit_idx,
                                     u8 clk_gate_flags, spinlock_t *lock);
void clk_unregister_gate(struct clk *clk);
void clk_hw_unregister_gate(struct clk_hw *hw);

static inline bool clk_hw_can_set_rate_parent(const struct clk_hw *hw)
{ return clk_hw_get_flags(hw) & CLK_SET_RATE_PARENT; }

struct clk_fractional_divider {
    struct clk_hw hw;
    void __iomem *reg;
    u8 mshift, mwidth, nshift, nwidth, flags;
    void (*approximation)(struct clk_hw *, unsigned long, unsigned long *,
                          unsigned long *, unsigned long *);
    spinlock_t *lock;
};
#define to_clk_fd(hwptr) container_of(hwptr, struct clk_fractional_divider, hw)
#define CLK_FRAC_DIVIDER_ZERO_BASED BIT(0)
#define CLK_FRAC_DIVIDER_BIG_ENDIAN BIT(1)
#define CLK_FRAC_DIVIDER_POWER_OF_TWO_PS BIT(2)

extern const struct clk_ops clk_fractional_divider_ops;
void clk_fractional_divider_general_approximation(struct clk_hw *hw, unsigned long rate,
        unsigned long *parent_rate, unsigned long *m, unsigned long *n);
struct clk *clk_register_fractional_divider(struct device *dev, const char *name,
        const char *parent, unsigned long flags, void __iomem *reg, u8 mshift, u8 mwidth,
        u8 nshift, u8 nwidth, u8 divider_flags, spinlock_t *lock);
struct clk_hw *clk_hw_register_fractional_divider(struct device *dev, const char *name,
        const char *parent, unsigned long flags, void __iomem *reg, u8 mshift, u8 mwidth,
        u8 nshift, u8 nwidth, u8 divider_flags, spinlock_t *lock);
void clk_hw_unregister_fractional_divider(struct clk_hw *hw);
#endif
