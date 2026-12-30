/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/bitmap.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/irqdesc.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/property.h>
#include <linux/string.h>
#include "pinctrl-intel.h"

#define REVID 0x00
#define PADBAR 0x0c
#define PADCFG0_RXEVCFG_MASK GENMASK(26, 25)
#define PADCFG0_PREGFRXSEL BIT(24)
#define PADCFG0_RXINV BIT(23)
#define PADCFG0_ROUTES GENMASK(20, 17)
#define PADCFG0_PMODE_MASK GENMASK(13, 10)
#define PADCFG0_GPIORXDIS BIT(9)
#define PADCFG0_GPIOTXDIS BIT(8)
#define PADCFG0_GPIORXSTATE BIT(1)
#define PADCFG0_GPIOTXSTATE BIT(0)
#define PADCFG1_TERM_UP BIT(13)
#define PADCFG1_TERM_MASK GENMASK(12, 10)
#define PADCFG2_DEBOUNCE_MASK GENMASK(4, 1)
#define PADCFG2_DEBEN BIT(0)

/* A GPIO offset is an ACPI line number. A pin is a physical pad number.
 * Each pad group independently indexes its ownership and interrupt words. */
struct intel_pad {
    const struct intel_community *community;
    const struct intel_padgroup *group;
    unsigned int bit;
    void __iomem *cfg;
};

static bool intel_get_pad(struct intel_pinctrl *pctrl, unsigned int number, bool gpio,
                          struct intel_pad *pad)
{
    for (size_t i = 0; i < pctrl->ncommunities; ++i) {
        const struct intel_community *c = &pctrl->communities[i];
        if (!gpio && number - c->pin_base >= c->npins) continue;
        for (size_t j = 0; j < c->ngpps; ++j) {
            const struct intel_padgroup *g = &c->gpps[j];
            if (gpio && g->gpio_base < 0) continue;
            unsigned int bit = number - (gpio ? (unsigned int)g->gpio_base : g->base);
            if (bit >= g->size) continue;
            unsigned int index = g->base - c->pin_base + bit;
            if (c->pad_map) index = c->pad_map[index];
            unsigned int stride = c->features & PINCTRL_FEATURE_DEBOUNCE ? 16 : 8;
            *pad = (struct intel_pad) {
                .community = c, .group = g, .bit = bit, .cfg = c->pad_regs + index * stride,
            };
            return true;
        }
    }
    return false;
}

static bool intel_pad_owned(const struct intel_pad *pad)
{
    const struct intel_community *c = pad->community;
    if (!c->padown_offset) return true;
    unsigned int reg = pad->group->padown_num + pad->bit / 8;
    u32 ownership = readl(c->regs + c->padown_offset + 4 * reg);
    return !(ownership & (0xfU << (4 * (pad->bit % 8))));
}

static bool intel_pad_acpi_mode(const struct intel_pad *pad)
{
    const struct intel_community *c = pad->community;
    return c->hostown_offset &&
           !(readl(c->regs + c->hostown_offset + 4 * pad->group->reg_num) & BIT(pad->bit));
}

static bool intel_pad_locked(const struct intel_pad *pad, bool tx)
{
    const struct intel_community *c = pad->community;
    if (!c->padcfglock_offset) return false;
    unsigned int offset = c->padcfglock_offset + pad->group->reg_num * 8 + (tx ? 4 : 0);
    return !!(readl(c->regs + offset) & BIT(pad->bit));
}

/* Called under the controller lock. A locked pad may already have the state
 * supplied by firmware, in which case no register write is necessary. */
static int intel_update_pad(const struct intel_pad *pad, unsigned int reg, u32 mask, u32 value)
{
    if (!intel_pad_owned(pad)) return -EBUSY;
    void __iomem *addr = pad->cfg + reg;
    u32 old = readl(addr), changed = (old ^ value) & mask;
    if (!changed) return 0;
    if ((reg || (changed & ~PADCFG0_GPIOTXSTATE)) && intel_pad_locked(pad, false)) return -EPERM;
    if (!reg && (changed & PADCFG0_GPIOTXSTATE) && intel_pad_locked(pad, true)) return -EPERM;
    writel((old & ~mask) | (value & mask), addr);
    return ((readl(addr) ^ value) & mask) ? -EIO : 0;
}

static int intel_get_groups_count(struct pinctrl_dev *pctldev)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    return pctrl->soc->ngroups;
}

static const char *intel_get_group_name(struct pinctrl_dev *pctldev, unsigned int selector)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    return selector < pctrl->soc->ngroups ? pctrl->soc->groups[selector].grp.name : NULL;
}

static int intel_get_group_pins(struct pinctrl_dev *pctldev, unsigned int selector,
                                const unsigned int **pins, unsigned int *npins)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    if (selector >= pctrl->soc->ngroups) return -EINVAL;
    *pins = pctrl->soc->groups[selector].grp.pins;
    *npins = pctrl->soc->groups[selector].grp.npins;
    return 0;
}

static const struct pinctrl_ops intel_pinctrl_ops = {
    .get_groups_count = intel_get_groups_count,
    .get_group_name = intel_get_group_name,
    .get_group_pins = intel_get_group_pins,
};

static int intel_get_functions_count(struct pinctrl_dev *pctldev)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    return pctrl->soc->nfunctions;
}

static const char *intel_get_function_name(struct pinctrl_dev *pctldev, unsigned int selector)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    return selector < pctrl->soc->nfunctions ? pctrl->soc->functions[selector].func.name : NULL;
}

static int intel_get_function_groups(struct pinctrl_dev *pctldev, unsigned int selector,
                                     const char *const **groups, unsigned int *ngroups)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    if (selector >= pctrl->soc->nfunctions) return -EINVAL;
    *groups = pctrl->soc->functions[selector].func.groups;
    *ngroups = pctrl->soc->functions[selector].func.ngroups;
    return 0;
}

static int intel_pinmux_set_mux(struct pinctrl_dev *pctldev, unsigned int function, unsigned int group)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    const struct intel_pinctrl_soc_data *soc = pctrl->soc;
    if (function >= soc->nfunctions || group >= soc->ngroups) return -EINVAL;
    const struct intel_pingroup *grp = &soc->groups[group];
    const struct pinfunction *fn = &soc->functions[function].func;
    size_t idx;
    for (idx = 0; idx < fn->ngroups; ++idx)
        if (!strcmp(fn->groups[idx], grp->grp.name)) break;
    if (idx == fn->ngroups) return -EINVAL;
    unsigned long flags;
    raw_spin_lock_irqsave(&pctrl->lock, flags);
    int ret = 0;
    struct intel_pad pad;
    for (idx = 0; idx < grp->grp.npins; idx++) {
        if (!intel_get_pad(pctrl, grp->grp.pins[idx], false, &pad) ||
            !intel_pad_owned(&pad) || intel_pad_locked(&pad, false)) {
            ret = -EBUSY;
            break;
        }
    }
    for (idx = 0; !ret && idx < grp->grp.npins; idx++) {
        unsigned int mode = grp->modes ? grp->modes[idx] : grp->mode;
        intel_get_pad(pctrl, grp->grp.pins[idx], false, &pad);
        ret = intel_update_pad(&pad, 0, PADCFG0_PMODE_MASK, mode << 10);
    }
    raw_spin_unlock_irqrestore(&pctrl->lock, flags);
    return ret;
}

static int intel_gpio_set_gpio_mode(const struct intel_pad *pad)
{
    return intel_update_pad(pad, 0, PADCFG0_PMODE_MASK | PADCFG0_ROUTES |
                            PADCFG0_GPIORXDIS | PADCFG0_GPIOTXDIS, PADCFG0_GPIOTXDIS);
}

static int intel_gpio_request_enable(struct pinctrl_dev *pctldev,
                                      struct pinctrl_gpio_range *range, unsigned int pin)
{
    (void)range;
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    struct intel_pad pad;
    if (!intel_get_pad(pctrl, pin, false, &pad)) return -EINVAL;
    unsigned long flags;
    raw_spin_lock_irqsave(&pctrl->lock, flags);
    int ret = -EBUSY;
    if (intel_pad_owned(&pad))
        ret = (readl(pad.cfg) & PADCFG0_PMODE_MASK) ? intel_gpio_set_gpio_mode(&pad) : 0;
    raw_spin_unlock_irqrestore(&pctrl->lock, flags);
    return ret;
}

static int intel_gpio_set_direction(struct pinctrl_dev *pctldev, struct pinctrl_gpio_range *range,
                                     unsigned int pin, bool input)
{
    (void)range;
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    struct intel_pad pad;
    if (!intel_get_pad(pctrl, pin, false, &pad)) return -EINVAL;
    unsigned long flags;
    raw_spin_lock_irqsave(&pctrl->lock, flags);
    int ret = intel_update_pad(&pad, 0, PADCFG0_GPIORXDIS | PADCFG0_GPIOTXDIS,
                               input ? PADCFG0_GPIOTXDIS : PADCFG0_GPIORXDIS);
    raw_spin_unlock_irqrestore(&pctrl->lock, flags);
    return ret;
}

static const struct pinmux_ops intel_pinmux_ops = {
    .get_functions_count = intel_get_functions_count,
    .get_function_name = intel_get_function_name,
    .get_function_groups = intel_get_function_groups,
    .set_mux = intel_pinmux_set_mux,
    .gpio_request_enable = intel_gpio_request_enable,
    .gpio_set_direction = intel_gpio_set_direction,
};

static const unsigned int intel_term_ohms[] = { 0, 1000, 5000, 833, 20000, 0, 4000, 0 };

static int intel_config_get(struct pinctrl_dev *pctldev, unsigned int pin, unsigned long *config)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    struct intel_pad pad;
    if (!intel_get_pad(pctrl, pin, false, &pad) || !intel_pad_owned(&pad)) return -EINVAL;
    enum pin_config_param param = pinconf_to_config_param(*config);
    u32 cfg = readl(pad.cfg + 4);
    unsigned int arg = intel_term_ohms[(cfg & PADCFG1_TERM_MASK) >> 10];
    switch (param) {
    case PIN_CONFIG_BIAS_DISABLE:
        if (cfg & PADCFG1_TERM_MASK) return -EINVAL;
        break;
    case PIN_CONFIG_BIAS_PULL_UP:
    case PIN_CONFIG_BIAS_PULL_DOWN:
        if (!arg || !!(cfg & PADCFG1_TERM_UP) != (param == PIN_CONFIG_BIAS_PULL_UP))
            return -EINVAL;
        break;
    case PIN_CONFIG_INPUT_DEBOUNCE:
        if (!(pad.community->features & PINCTRL_FEATURE_DEBOUNCE)) return -ENOTSUPP;
        cfg = readl(pad.cfg + 8);
        if (!(cfg & PADCFG2_DEBEN)) return -EINVAL;
        arg = (31250U << ((cfg & PADCFG2_DEBOUNCE_MASK) >> 1)) / 1000;
        break;
    default:
        return -ENOTSUPP;
    }
    *config = pinconf_to_config_packed(param, arg);
    return 0;
}

static int intel_config_set_one(const struct intel_pad *pad, unsigned long config)
{
    unsigned int arg = pinconf_to_config_argument(config);
    enum pin_config_param param = pinconf_to_config_param(config);
    if (param == PIN_CONFIG_INPUT_DEBOUNCE) {
        if (!(pad->community->features & PINCTRL_FEATURE_DEBOUNCE)) return -ENOTSUPP;
        u64 periods = (u64)arg * 1000 / 31250;
        unsigned int exponent = 0;
        while ((1ULL << exponent) < periods) ++exponent;
        if (arg && (exponent < 3 || exponent > 15)) return -EINVAL;
        int ret = intel_update_pad(pad, 0, PADCFG0_PREGFRXSEL, arg ? PADCFG0_PREGFRXSEL : 0);
        if (ret) return ret;
        return intel_update_pad(pad, 8, PADCFG2_DEBOUNCE_MASK | PADCFG2_DEBEN,
                                arg ? (exponent << 1) | PADCFG2_DEBEN : 0);
    }
    u32 term = 0;
    if (param == PIN_CONFIG_BIAS_PULL_UP || param == PIN_CONFIG_BIAS_PULL_DOWN) {
        if (arg == 1) arg = 5000;
        if (!arg || (param == PIN_CONFIG_BIAS_PULL_DOWN && arg <= 1000 &&
                     !(pad->community->features & PINCTRL_FEATURE_1K_PD))) return -EINVAL;
        unsigned int index;
        for (index = 1; index < ARRAY_SIZE(intel_term_ohms); ++index)
            if (intel_term_ohms[index] == arg) break;
        if (index == ARRAY_SIZE(intel_term_ohms)) return -EINVAL;
        term = (index << 10) | (param == PIN_CONFIG_BIAS_PULL_UP ? PADCFG1_TERM_UP : 0);
    } else if (param != PIN_CONFIG_BIAS_DISABLE) {
        return -ENOTSUPP;
    }
    return intel_update_pad(pad, 4, PADCFG1_TERM_MASK | PADCFG1_TERM_UP, term);
}

static int intel_config_set(struct pinctrl_dev *pctldev, unsigned int pin, unsigned long *configs,
                            unsigned int num_configs)
{
    struct intel_pinctrl *pctrl = pinctrl_dev_get_drvdata(pctldev);
    struct intel_pad pad;
    if (!intel_get_pad(pctrl, pin, false, &pad)) return -EINVAL;
    unsigned long flags;
    raw_spin_lock_irqsave(&pctrl->lock, flags);
    int ret = 0;
    for (unsigned int i = 0; !ret && i < num_configs; ++i)
        ret = intel_config_set_one(&pad, configs[i]);
    raw_spin_unlock_irqrestore(&pctrl->lock, flags);
    return ret;
}

static const struct pinconf_ops intel_pinconf_ops = {
    .is_generic = true,
    .pin_config_get = intel_config_get,
    .pin_config_set = intel_config_set,
};

static int intel_gpio_get(struct gpio_chip *gc, unsigned int offset)
{
    struct intel_pad pad;
    if (!intel_get_pad(gpiochip_get_data(gc), offset, true, &pad)) return -EINVAL;
    u32 cfg = readl(pad.cfg);
    return !!(cfg & ((cfg & PADCFG0_GPIOTXDIS) ? PADCFG0_GPIORXSTATE : PADCFG0_GPIOTXSTATE));
}

static int intel_gpio_set_value(struct gpio_chip *gc, unsigned int offset, int value)
{
    struct intel_pinctrl *pctrl = gpiochip_get_data(gc);
    struct intel_pad pad;
    if (!intel_get_pad(pctrl, offset, true, &pad)) return -EINVAL;
    unsigned long flags;
    raw_spin_lock_irqsave(&pctrl->lock, flags);
    int ret = intel_update_pad(&pad, 0, PADCFG0_GPIOTXSTATE, value ? PADCFG0_GPIOTXSTATE : 0);
    raw_spin_unlock_irqrestore(&pctrl->lock, flags);
    return ret;
}

static void intel_gpio_set(struct gpio_chip *gc, unsigned int offset, int value)
{
    intel_gpio_set_value(gc, offset, value);
}

static int intel_gpio_get_direction(struct gpio_chip *gc, unsigned int offset)
{
    struct intel_pad pad;
    if (!intel_get_pad(gpiochip_get_data(gc), offset, true, &pad)) return -EINVAL;
    u32 cfg = readl(pad.cfg);
    if (cfg & PADCFG0_PMODE_MASK) return -EINVAL;
    return cfg & PADCFG0_GPIOTXDIS ? GPIO_LINE_DIRECTION_IN : GPIO_LINE_DIRECTION_OUT;
}

static int intel_gpio_direction_output(struct gpio_chip *gc, unsigned int offset, int value)
{
    int ret = intel_gpio_set_value(gc, offset, value);
    return ret ? ret : pinctrl_gpio_direction_output(gc, offset);
}

static int intel_gpio_init_valid_mask(struct gpio_chip *gc, unsigned long *mask, unsigned int ngpio)
{
    struct intel_pinctrl *pctrl = gpiochip_get_data(gc);
    struct intel_pad pad;
    for (unsigned int line = 0; line < ngpio; ++line)
        if (!intel_get_pad(pctrl, line, true, &pad)) clear_bit(line, mask);
    return 0;
}

static int intel_gpio_add_pin_ranges(struct gpio_chip *gc)
{
    struct intel_pinctrl *pctrl = gpiochip_get_data(gc);
    for (size_t i = 0; i < pctrl->ncommunities; ++i) {
        const struct intel_community *c = &pctrl->communities[i];
        for (size_t j = 0; j < c->ngpps; ++j) {
            const struct intel_padgroup *g = &c->gpps[j];
            if (g->gpio_base < 0) continue;
            int ret = gpiochip_add_pin_range(gc, dev_name(pctrl->dev), g->gpio_base, g->base, g->size);
            if (ret) return ret;
        }
    }
    return 0;
}

static void intel_gpio_irq_ack(struct irq_data *data)
{
    struct gpio_chip *gc = irq_data_get_irq_chip_data(data);
    struct intel_pad pad;
    if (!intel_get_pad(gpiochip_get_data(gc), irqd_to_hwirq(data), true, &pad)) return;
    writel(BIT(pad.bit), pad.community->regs + pad.community->is_offset + 4 * pad.group->reg_num);
}

static void intel_gpio_irq_mask_unmask(struct irq_data *data, bool mask)
{
    struct gpio_chip *gc = irq_data_get_irq_chip_data(data);
    struct intel_pinctrl *pctrl = gpiochip_get_data(gc);
    unsigned int line = irqd_to_hwirq(data);
    struct intel_pad pad;
    if (!intel_get_pad(pctrl, line, true, &pad)) return;
    const struct intel_community *c = pad.community;
    unsigned int offset = 4 * pad.group->reg_num;
    void __iomem *reg = c->regs + c->ie_offset + offset;
    unsigned long flags;
    raw_spin_lock_irqsave(&pctrl->lock, flags);
    u32 enable = readl(reg);
    if (mask) {
        writel(enable & ~BIT(pad.bit), reg);
        gpiochip_disable_irq(gc, line);
    } else {
        gpiochip_enable_irq(gc, line);
        writel(BIT(pad.bit), c->regs + c->is_offset + offset);
        writel(enable | BIT(pad.bit), reg);
    }
    raw_spin_unlock_irqrestore(&pctrl->lock, flags);
}

static void intel_gpio_irq_mask(struct irq_data *data) { intel_gpio_irq_mask_unmask(data, true); }
static void intel_gpio_irq_unmask(struct irq_data *data) { intel_gpio_irq_mask_unmask(data, false); }

static int intel_gpio_irq_type(struct irq_data *data, unsigned int type)
{
    struct gpio_chip *gc = irq_data_get_irq_chip_data(data);
    struct intel_pinctrl *pctrl = gpiochip_get_data(gc);
    struct intel_pad pad;
    if (!intel_get_pad(pctrl, irqd_to_hwirq(data), true, &pad)) return -EINVAL;
    if (intel_pad_acpi_mode(&pad)) return -EPERM;
    u32 value;
    switch (type) {
    case IRQ_TYPE_LEVEL_HIGH: value = 0; break;
    case IRQ_TYPE_LEVEL_LOW: value = PADCFG0_RXINV; break;
    case IRQ_TYPE_EDGE_RISING: value = BIT(25); break;
    case IRQ_TYPE_EDGE_FALLING: value = BIT(25) | PADCFG0_RXINV; break;
    case IRQ_TYPE_EDGE_BOTH: value = PADCFG0_RXEVCFG_MASK; break;
    case IRQ_TYPE_NONE: value = BIT(26); break;
    default: return -EINVAL;
    }
    unsigned long flags;
    raw_spin_lock_irqsave(&pctrl->lock, flags);
    int ret = intel_gpio_set_gpio_mode(&pad);
    if (!ret) ret = intel_update_pad(&pad, 0, PADCFG0_RXEVCFG_MASK | PADCFG0_RXINV, value);
    if (!ret && type)
        irq_set_handler_locked(data, type & IRQ_TYPE_LEVEL_MASK ? handle_level_irq : handle_edge_irq);
    raw_spin_unlock_irqrestore(&pctrl->lock, flags);
    return ret;
}

static const struct irq_chip intel_gpio_irq_chip = {
    .name = "intel-gpio",
    .irq_mask = intel_gpio_irq_mask,
    .irq_unmask = intel_gpio_irq_unmask,
    .irq_ack = intel_gpio_irq_ack,
    .irq_set_type = intel_gpio_irq_type,
    .flags = IRQCHIP_IMMUTABLE | IRQCHIP_SET_TYPE_MASKED,
    GPIOCHIP_IRQ_RESOURCE_HELPERS,
};

/* Shared parent: handle only asserted and unmasked pins. Never hold the pad
 * lock across child dispatch, which may acknowledge and mask the same line. */
static irqreturn_t intel_gpio_irq(int irq, void *data)
{
    (void)irq;
    struct intel_pinctrl *pctrl = data;
    struct gpio_chip *gc = &pctrl->chip;
    irqreturn_t result = IRQ_NONE;
    for (size_t i = 0; i < pctrl->ncommunities; ++i) {
        const struct intel_community *c = &pctrl->communities[i];
        for (size_t j = 0; j < c->ngpps; ++j) {
            const struct intel_padgroup *g = &c->gpps[j];
            if (g->gpio_base < 0) continue;
            unsigned int offset = g->reg_num * 4;
            u32 pending = readl(c->regs + c->is_offset + offset) &
                          readl(c->regs + c->ie_offset + offset) & GENMASK(g->size - 1, 0);
            while (pending) {
                unsigned int line = g->gpio_base + __builtin_ctz(pending);
                pending &= pending - 1;
                if (!generic_handle_domain_irq(gc->irq.domain, line)) result = IRQ_HANDLED;
            }
        }
    }
    return result;
}

static int intel_gpio_irq_init_hw(struct gpio_chip *gc)
{
    struct intel_pinctrl *pctrl = gpiochip_get_data(gc);
    for (size_t i = 0; i < pctrl->ncommunities; ++i) {
        const struct intel_community *c = &pctrl->communities[i];
        for (size_t j = 0; j < c->ngpps; ++j) {
            const struct intel_padgroup *g = &c->gpps[j];
            if (g->gpio_base < 0) continue;
            unsigned int offset = 4 * g->reg_num;
            u32 mask = GENMASK(g->size - 1, 0);
            if (c->hostown_offset)
                mask &= readl(c->regs + c->hostown_offset + offset);
            void __iomem *enable = c->regs + c->ie_offset + offset;
            writel(readl(enable) & ~mask, enable);
            writel(mask, c->regs + c->is_offset + offset);
        }
    }
    return 0;
}

static int intel_pinctrl_add_padgroups(struct intel_pinctrl *pctrl, struct intel_community *c)
{
    if (!c->gpps) {
        if (!c->gpp_size || c->gpp_size > INTEL_PINCTRL_MAX_GPP_SIZE) return -EINVAL;
        c->ngpps = (c->npins + c->gpp_size - 1) / c->gpp_size;
    }
    struct intel_padgroup *groups = devm_kcalloc(pctrl->dev, c->ngpps, sizeof(*groups), GFP_KERNEL);
    if (!groups) return -ENOMEM;
    unsigned int ownership = 0;
    for (size_t i = 0; i < c->ngpps; ++i) {
        struct intel_padgroup *g = &groups[i];
        if (c->gpps) {
            *g = c->gpps[i];
        } else {
            unsigned int remaining = c->npins - i * c->gpp_size;
            g->base = c->pin_base + i * c->gpp_size;
            g->size = remaining < c->gpp_size ? remaining : c->gpp_size;
            g->reg_num = i;
        }
        if (!g->size || g->size > INTEL_PINCTRL_MAX_GPP_SIZE ||
            g->base < c->pin_base || g->base - c->pin_base + g->size > c->npins)
            return -EINVAL;
        if (g->gpio_base == INTEL_GPIO_BASE_MATCH) g->gpio_base = g->base;
        if (g->gpio_base == INTEL_GPIO_BASE_ZERO) g->gpio_base = 0;
        g->padown_num = ownership;
        ownership += c->gpp_num_padown_regs ? c->gpp_num_padown_regs : (g->size + 7) / 8;
        if (g->gpio_base >= 0 && g->gpio_base + g->size > pctrl->chip.ngpio) {
            if (g->gpio_base + g->size > UINT16_MAX) return -EINVAL;
            pctrl->chip.ngpio = g->gpio_base + g->size;
        }
    }
    c->gpps = groups;
    return 0;
}

static int intel_pinctrl_probe_community(struct platform_device *pdev, struct intel_pinctrl *pctrl,
                                         struct intel_community *c)
{
    struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, c->barno);
    if (!res || resource_size(res) < PADBAR + 4) return -EINVAL;
    c->regs = devm_platform_ioremap_resource(pdev, c->barno);
    if (IS_ERR(c->regs)) return PTR_ERR(c->regs);
    u32 revision = readl(c->regs + REVID);
    u32 base = readl(c->regs + PADBAR);
    if (revision == UINT32_MAX || (base & 3) || !c->npins) return -ENODEV;
    if ((revision >> 16) >= 0x94)
        c->features |= PINCTRL_FEATURE_DEBOUNCE | PINCTRL_FEATURE_1K_PD;
    unsigned int stride = c->features & PINCTRL_FEATURE_DEBOUNCE ? 16 : 8;
    if (base >= resource_size(res) || c->npins > (resource_size(res) - base) / stride)
        return -EINVAL;
    c->pad_regs = c->regs + base;
    int ret = intel_pinctrl_add_padgroups(pctrl, c);
    if (ret) return ret;
    for (size_t i = 0; i < c->ngpps; ++i) {
        const struct intel_padgroup *g = &c->gpps[i];
        if (c->ie_offset + (g->reg_num + 1) * 4 > base ||
            c->is_offset + (g->reg_num + 1) * 4 > base ||
            c->hostown_offset + (g->reg_num + 1) * 4 > base ||
            c->padcfglock_offset + (g->reg_num + 1) * 8 > base ||
            c->padown_offset + (g->padown_num + (g->size + 7) / 8) * 4 > base)
            return -EINVAL;
    }
    if (c->pad_map)
        for (size_t i = 0; i < c->npins; ++i)
            if (c->pad_map[i] >= (resource_size(res) - base) / stride) return -EINVAL;
    return 0;
}

/** @brief Map each firmware community and publish the pinctrl and GPIO providers. */
int intel_pinctrl_probe(struct platform_device *pdev, const struct intel_pinctrl_soc_data *soc)
{
    if (!soc || !soc->npins || !soc->ncommunities) return -ENODEV;
    struct device *dev = &pdev->dev;
    struct intel_pinctrl *pctrl = devm_kzalloc(dev, sizeof(*pctrl), GFP_KERNEL);
    if (!pctrl) return -ENOMEM;
    pctrl->dev = dev;
    pctrl->soc = soc;
    raw_spin_lock_init(&pctrl->lock);
    pctrl->irq = platform_get_irq(pdev, 0);
    if (pctrl->irq < 0) return pctrl->irq;
    pctrl->communities = devm_kcalloc(dev, soc->ncommunities, sizeof(*pctrl->communities), GFP_KERNEL);
    if (!pctrl->communities) return -ENOMEM;
    pctrl->ncommunities = soc->ncommunities;
    pctrl->chip = (struct gpio_chip) {
        .label = dev_name(dev), .parent = dev, .owner = THIS_MODULE, .base = -1,
        .request = gpiochip_generic_request, .free = gpiochip_generic_free,
        .get_direction = intel_gpio_get_direction, .direction_input = pinctrl_gpio_direction_input,
        .direction_output = intel_gpio_direction_output, .get = intel_gpio_get, .set = intel_gpio_set,
        .set_config = gpiochip_generic_config, .add_pin_ranges = intel_gpio_add_pin_ranges,
        .init_valid_mask = intel_gpio_init_valid_mask,
    };
    for (size_t i = 0; i < soc->ncommunities; ++i) {
        pctrl->communities[i] = soc->communities[i];
        int ret = intel_pinctrl_probe_community(pdev, pctrl, &pctrl->communities[i]);
        if (ret) return ret;
    }
    pctrl->pctldesc = (struct pinctrl_desc) {
        .name = dev_name(dev), .npins = soc->npins, .pins = soc->pins,
        .pctlops = &intel_pinctrl_ops, .pmxops = &intel_pinmux_ops, .confops = &intel_pinconf_ops,
        .owner = THIS_MODULE,
    };
    if (!soc->pins) {
        struct pinctrl_pin_desc *pins = devm_kcalloc(dev, soc->npins, sizeof(*pins), GFP_KERNEL);
        if (!pins) return -ENOMEM;
        for (unsigned int i = 0; i < soc->npins; ++i) pins[i].number = i;
        pctrl->pctldesc.pins = pins;
    }
    pctrl->pctldev = devm_pinctrl_register(dev, &pctrl->pctldesc, pctrl);
    if (IS_ERR(pctrl->pctldev)) return PTR_ERR(pctrl->pctldev);
    struct gpio_irq_chip *girq = &pctrl->chip.irq;
    gpio_irq_chip_set_chip(girq, &intel_gpio_irq_chip);
    girq->handler = handle_simple_irq;
    girq->init_hw = intel_gpio_irq_init_hw;
    int ret = devm_gpiochip_add_data(dev, &pctrl->chip, pctrl);
    if (ret) return ret;
    ret = devm_request_irq(dev, pctrl->irq, intel_gpio_irq, IRQF_SHARED, dev_name(dev), pctrl);
    if (ret) return ret;
    platform_set_drvdata(pdev, pctrl);
    return 0;
}
EXPORT_SYMBOL_GPL(intel_pinctrl_probe);

const struct intel_pinctrl_soc_data *intel_pinctrl_get_soc_data(struct platform_device *pdev)
{
    return device_get_match_data(&pdev->dev);
}
EXPORT_SYMBOL_GPL(intel_pinctrl_get_soc_data);

int intel_pinctrl_probe_by_hid(struct platform_device *pdev)
{
    return intel_pinctrl_probe(pdev, intel_pinctrl_get_soc_data(pdev));
}
EXPORT_SYMBOL_GPL(intel_pinctrl_probe_by_hid);
