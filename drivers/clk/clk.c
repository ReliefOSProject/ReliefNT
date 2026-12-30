/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk-provider.h>
#include <linux/compiler.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/kref.h>
#include <linux/slab.h>
#include <linux/string.h>

/* Consumer handles outlive the provider if a driver is unbound. The core
 * then has no hardware, so later enables fail without touching freed MMIO. */
struct clk {
    struct clk_core *core;
    const char *dev_id;
    const char *con_id;
};
struct clk_core {
    const char *name;
    const struct clk_ops *ops;
    struct clk_hw *hw;
    struct device *dev;
    struct clk_core *parent;
    const char **parents;
    u8 num_parents, parent_index;
    unsigned long rate, accuracy, flags;
    unsigned int prepare_count, enable_count;
    struct list_head node;
    struct kref ref;
};

static LIST_HEAD(clk_list);
static DEFINE_MUTEX(prepare_lock);
static DEFINE_SPINLOCK(enable_lock);

static void clk_core_release(struct kref *ref)
{
    struct clk_core *core = container_of(ref, struct clk_core, ref);
    if (core->parents) {
        for (unsigned int i = 0; i < core->num_parents; ++i) kfree(core->parents[i]);
        kfree(core->parents);
    }
    kfree(core->name);
    kfree(core);
}

static struct clk_core *clk_core_lookup(const char *name)
{
    struct clk_core *core;
    if (!name) return NULL;
    list_for_each_entry(core, &clk_list, node)
        if (!strcmp(core->name, name)) return core;
    return NULL;
}

static struct clk_core *clk_core_parent(struct clk_core *core, unsigned int index)
{
    if (index >= core->num_parents) return NULL;
    struct clk_core *parent = clk_core_lookup(core->parents[index]);
    for (struct clk_core *c = parent; c; c = c->parent)
        if (c == core) return NULL;
    return parent;
}

static void clk_core_recalc(struct clk_core *core)
{
    unsigned long rate = core->parent ? core->parent->rate : 0;
    unsigned long accuracy = core->parent ? core->parent->accuracy : 0;
    if (core->ops->recalc_rate) rate = core->ops->recalc_rate(core->hw, rate);
    if (core->ops->recalc_accuracy) accuracy = core->ops->recalc_accuracy(core->hw, accuracy);
    WRITE_ONCE(core->rate, rate);
    WRITE_ONCE(core->accuracy, accuracy);
    struct clk_core *child;
    list_for_each_entry(child, &clk_list, node)
        if (child->parent == core) clk_core_recalc(child);
}

#define CLK_LAST_CRITICAL(c, count) (((c)->flags & CLK_IS_CRITICAL) && (c)->count == 1)

static void clk_core_unprepare(struct clk_core *core)
{
    if (!core || !core->prepare_count) return;
    if (CLK_LAST_CRITICAL(core, prepare_count) || --core->prepare_count) return;
    if (core->hw && core->ops->unprepare) core->ops->unprepare(core->hw);
    clk_core_unprepare(core->parent);
}

static int clk_core_prepare(struct clk_core *core)
{
    if (!core) return 0;
    if (!core->hw) return -ENODEV;
    if (!core->prepare_count) {
        int ret = clk_core_prepare(core->parent);
        if (ret) return ret;
        if (core->ops->prepare) {
            ret = core->ops->prepare(core->hw);
            if (ret) {
                clk_core_unprepare(core->parent);
                return ret;
            }
        }
    }
    ++core->prepare_count;
    return 0;
}

static void clk_core_disable(struct clk_core *core)
{
    if (!core || !core->enable_count) return;
    if (CLK_LAST_CRITICAL(core, enable_count) || --core->enable_count) return;
    if (core->hw && core->ops->disable) core->ops->disable(core->hw);
    clk_core_disable(core->parent);
}

static int clk_core_enable(struct clk_core *core)
{
    if (!core) return 0;
    if (!core->hw) return -ENODEV;
    if (!core->prepare_count) return -ESHUTDOWN;
    if (!core->enable_count) {
        int ret = clk_core_enable(core->parent);
        if (ret) return ret;
        if (core->ops->enable) {
            ret = core->ops->enable(core->hw);
            if (ret) {
                clk_core_disable(core->parent);
                return ret;
            }
        }
    }
    ++core->enable_count;
    return 0;
}

int clk_prepare(struct clk *clk)
{
    if (!clk) return 0;
    mutex_lock(&prepare_lock);
    int ret = clk_core_prepare(clk->core);
    mutex_unlock(&prepare_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(clk_prepare);

void clk_unprepare(struct clk *clk)
{
    if (IS_ERR_OR_NULL(clk)) return;
    mutex_lock(&prepare_lock);
    clk_core_unprepare(clk->core);
    mutex_unlock(&prepare_lock);
}
EXPORT_SYMBOL_GPL(clk_unprepare);

int clk_enable(struct clk *clk)
{
    if (!clk) return 0;
    unsigned long flags;
    spin_lock_irqsave(&enable_lock, flags);
    int ret = clk_core_enable(clk->core);
    spin_unlock_irqrestore(&enable_lock, flags);
    return ret;
}
EXPORT_SYMBOL_GPL(clk_enable);

void clk_disable(struct clk *clk)
{
    if (IS_ERR_OR_NULL(clk)) return;
    unsigned long flags;
    spin_lock_irqsave(&enable_lock, flags);
    clk_core_disable(clk->core);
    spin_unlock_irqrestore(&enable_lock, flags);
}
EXPORT_SYMBOL_GPL(clk_disable);

static struct clk *clk_create_clk(struct clk_core *core, const char *con_id)
{
    struct clk *clk = kzalloc(sizeof(*clk), GFP_KERNEL);
    if (!clk) return ERR_PTR(-ENOMEM);
    if (con_id) {
        clk->con_id = kstrdup(con_id, GFP_KERNEL);
        if (!clk->con_id) {
            kfree(clk);
            return ERR_PTR(-ENOMEM);
        }
    }
    clk->core = core;
    kref_get(&core->ref);
    return clk;
}

void clk_put(struct clk *clk)
{
    if (IS_ERR_OR_NULL(clk)) return;
    kref_put(&clk->core->ref, clk_core_release);
    kfree(clk->con_id);
    kfree(clk);
}
EXPORT_SYMBOL(clk_put);

struct clk *clk_hw_get_clk(struct clk_hw *hw, const char *con_id)
{
    if (IS_ERR_OR_NULL(hw)) return ERR_PTR(-EINVAL);
    mutex_lock(&prepare_lock);
    struct clk *clk = hw->core ? clk_create_clk(hw->core, con_id) : ERR_PTR(-ENOENT);
    mutex_unlock(&prepare_lock);
    return clk;
}
EXPORT_SYMBOL(clk_hw_get_clk);

static int clk_init_parents(struct clk_core *core, const struct clk_init_data *init)
{
    if (!init->num_parents) return 0;
    if (!!init->parent_names + !!init->parent_data + !!init->parent_hws != 1) return -EINVAL;
    core->num_parents = init->num_parents;
    core->parents = kcalloc(core->num_parents, sizeof(*core->parents), GFP_KERNEL);
    if (!core->parents) return -ENOMEM;
    for (unsigned int i = 0; i < core->num_parents; ++i) {
        const char *name = init->parent_names ? init->parent_names[i] : NULL;
        const struct clk_hw *hw = init->parent_hws ? init->parent_hws[i] : NULL;
        if (init->parent_data) {
            const struct clk_parent_data *data = &init->parent_data[i];
            hw = data->hw;
            name = data->name ? data->name : data->fw_name;
        }
        if (hw) name = hw->core ? hw->core->name : hw->init ? hw->init->name : NULL;
        if (!name || !strcmp(name, core->name)) return -EINVAL;
        core->parents[i] = kstrdup(name, GFP_KERNEL);
        if (!core->parents[i]) return -ENOMEM;
    }
    return 0;
}

static int clk_core_reparent(struct clk_core *core, struct clk_core *next, u8 index, bool program)
{
    struct clk_core *old = core->parent;
    if (old == next && index == core->parent_index) return 0;
    if (core->prepare_count && next) {
        int ret = clk_core_prepare(next);
        if (ret) return ret;
    }
    unsigned long flags;
    spin_lock_irqsave(&enable_lock, flags);
    int ret = core->enable_count && next ? clk_core_enable(next) : 0;
    if (!ret) {
        if (program) ret = core->ops->set_parent(core->hw, index);
        if (!ret) {
            core->parent = next;
            core->parent_index = index;
        }
        if (core->enable_count) clk_core_disable(ret ? next : old);
    }
    spin_unlock_irqrestore(&enable_lock, flags);
    if (core->prepare_count) clk_core_unprepare(ret ? next : old);
    if (!ret) clk_core_recalc(core);
    return ret;
}

/** @brief Publish a clock provider and attach previously unresolved children.
 * Initialization data may be stack allocated. The hardware must remain
 * accessible until clk_hw_unregister() has returned. */
int clk_hw_register(struct device *dev, struct clk_hw *hw)
{
    if (!hw || !hw->init || !hw->init->name || !hw->init->ops || hw->core) return -EINVAL;
    const struct clk_init_data *init = hw->init;
    struct clk_core *core = kzalloc(sizeof(*core), GFP_KERNEL);
    if (!core) return -ENOMEM;
    kref_init(&core->ref);
    core->ops = init->ops;
    core->hw = hw;
    core->dev = dev;
    core->name = kstrdup(init->name, GFP_KERNEL);
    core->flags = init->flags;
    int ret = core->name ? clk_init_parents(core, init) : -ENOMEM;
    if (ret) goto free;
    mutex_lock(&prepare_lock);
    if (clk_core_lookup(core->name)) {
        ret = -EEXIST;
        goto unlock;
    }
    struct clk *clk = clk_create_clk(core, NULL);
    if (IS_ERR(clk)) {
        ret = PTR_ERR(clk);
        goto unlock;
    }
    hw->core = core;
    hw->clk = clk;
    hw->init = NULL;
    if (core->ops->init) {
        ret = core->ops->init(hw);
        if (ret) goto clear;
    }
    if (core->num_parents && core->ops->get_parent)
        core->parent_index = core->ops->get_parent(hw);
    core->parent = clk_core_parent(core, core->parent_index);
    clk_core_recalc(core);
    if (core->flags & CLK_IS_CRITICAL) {
        ret = clk_core_prepare(core);
        if (!ret) ret = clk_enable(clk);
        if (ret) {
            core->flags &= ~CLK_IS_CRITICAL;
            clk_core_unprepare(core);
            if (core->ops->terminate) core->ops->terminate(hw);
            goto clear;
        }
    }
    list_add_tail(&core->node, &clk_list);
    struct clk_core *child;
    list_for_each_entry(child, &clk_list, node) {
        if (child != core && !child->parent && child->num_parents &&
            clk_core_parent(child, child->parent_index) == core)
            clk_core_reparent(child, core, child->parent_index, false);
    }
    mutex_unlock(&prepare_lock);
    return 0;
clear:
    hw->core = NULL;
    hw->clk = NULL;
    clk_put(clk);
unlock:
    mutex_unlock(&prepare_lock);
free:
    kref_put(&core->ref, clk_core_release);
    return ret;
}
EXPORT_SYMBOL_GPL(clk_hw_register);

struct clk *clk_register(struct device *dev, struct clk_hw *hw)
{
    int ret = clk_hw_register(dev, hw);
    return ret ? ERR_PTR(ret) : hw->clk;
}
EXPORT_SYMBOL_GPL(clk_register);

void clk_hw_unregister(struct clk_hw *hw)
{
    if (IS_ERR_OR_NULL(hw)) return;
    mutex_lock(&prepare_lock);
    struct clk_core *core = hw->core;
    if (!core) {
        mutex_unlock(&prepare_lock);
        return;
    }
    list_del_init(&core->node);
    struct clk_core *child;
    list_for_each_entry(child, &clk_list, node)
        if (child->parent == core) clk_core_reparent(child, NULL, child->parent_index, false);
    unsigned long flags;
    spin_lock_irqsave(&enable_lock, flags);
    core->flags &= ~CLK_IS_CRITICAL;
    if (core->enable_count) {
        core->enable_count = 1;
        clk_core_disable(core);
    }
    core->hw = NULL;
    spin_unlock_irqrestore(&enable_lock, flags);
    if (core->prepare_count) {
        if (core->ops->unprepare) core->ops->unprepare(hw);
        core->prepare_count = 0;
        clk_core_unprepare(core->parent);
    }
    if (core->ops->terminate) core->ops->terminate(hw);
    core->parent = NULL;
    core->rate = 0;
    hw->core = NULL;
    clk_put(hw->clk);
    hw->clk = NULL;
    mutex_unlock(&prepare_lock);
    kref_put(&core->ref, clk_core_release);
}
EXPORT_SYMBOL_GPL(clk_hw_unregister);

void clk_unregister(struct clk *clk)
{
    if (!IS_ERR_OR_NULL(clk)) clk_hw_unregister(clk->core->hw);
}
EXPORT_SYMBOL_GPL(clk_unregister);

static void devm_clk_hw_release(void *data) { clk_hw_unregister(data); }

int devm_clk_hw_register(struct device *dev, struct clk_hw *hw)
{
    int ret = clk_hw_register(dev, hw);
    return ret ? ret : devm_add_action_or_reset(dev, devm_clk_hw_release, hw);
}
EXPORT_SYMBOL_GPL(devm_clk_hw_register);

void devm_clk_hw_unregister(struct device *dev, struct clk_hw *hw)
{
    devm_release_action(dev, devm_clk_hw_release, hw);
}
EXPORT_SYMBOL_GPL(devm_clk_hw_unregister);

struct clk *devm_clk_register(struct device *dev, struct clk_hw *hw)
{
    int ret = devm_clk_hw_register(dev, hw);
    return ret ? ERR_PTR(ret) : hw->clk;
}
EXPORT_SYMBOL_GPL(devm_clk_register);

struct clk_hw *__clk_get_hw(struct clk *clk) { return clk ? clk->core->hw : NULL; }
const char *__clk_get_name(const struct clk *clk) { return clk ? clk->core->name : NULL; }
const char *clk_hw_get_name(const struct clk_hw *hw) { return hw->core->name; }
unsigned long clk_hw_get_rate(const struct clk_hw *hw) { return READ_ONCE(hw->core->rate); }
unsigned long clk_hw_get_flags(const struct clk_hw *hw) { return hw->core->flags; }
unsigned int clk_hw_get_num_parents(const struct clk_hw *hw) { return hw->core->num_parents; }
struct clk_hw *clk_hw_get_parent(const struct clk_hw *hw)
{
    return hw->core->parent ? hw->core->parent->hw : NULL;
}
struct clk_hw *clk_hw_get_parent_by_index(const struct clk_hw *hw, unsigned int index)
{
    struct clk_core *parent = clk_core_parent(hw->core, index);
    return parent ? parent->hw : NULL;
}
bool clk_hw_is_enabled(const struct clk_hw *hw)
{
    const struct clk_ops *ops = hw->core->ops;
    return ops->is_enabled ? !!ops->is_enabled((struct clk_hw *)hw) : !!hw->core->enable_count;
}
bool clk_hw_is_prepared(const struct clk_hw *hw)
{
    const struct clk_ops *ops = hw->core->ops;
    return ops->is_prepared ? !!ops->is_prepared((struct clk_hw *)hw) : !!hw->core->prepare_count;
}
bool __clk_is_enabled(struct clk *clk)
{
    return clk && clk->core->hw && clk_hw_is_enabled(clk->core->hw);
}
EXPORT_SYMBOL_GPL(__clk_get_hw);
EXPORT_SYMBOL_GPL(__clk_get_name);
EXPORT_SYMBOL_GPL(clk_hw_get_name);
EXPORT_SYMBOL_GPL(clk_hw_get_rate);
EXPORT_SYMBOL_GPL(clk_hw_get_flags);
EXPORT_SYMBOL_GPL(clk_hw_get_num_parents);
EXPORT_SYMBOL_GPL(clk_hw_get_parent);
EXPORT_SYMBOL_GPL(clk_hw_get_parent_by_index);
EXPORT_SYMBOL_GPL(clk_hw_is_enabled);
EXPORT_SYMBOL_GPL(clk_hw_is_prepared);
EXPORT_SYMBOL_GPL(__clk_is_enabled);

bool clk_is_match(const struct clk *a, const struct clk *b)
{
    return a == b || (a && b && a->core == b->core);
}
EXPORT_SYMBOL(clk_is_match);

struct clk *clk_get_parent(struct clk *clk)
{
    if (!clk) return NULL;
    mutex_lock(&prepare_lock);
    struct clk_core *parent = clk->core->parent;
    struct clk *result = parent ? parent->hw->clk : NULL;
    mutex_unlock(&prepare_lock);
    return result;
}
EXPORT_SYMBOL_GPL(clk_get_parent);

int clk_set_parent(struct clk *clk, struct clk *parent)
{
    if (!clk) return 0;
    struct clk_core *core = clk->core;
    mutex_lock(&prepare_lock);
    int ret = -EINVAL;
    if (!core->hw) ret = -ENODEV;
    else if (core->parent == (parent ? parent->core : NULL)) ret = 0;
    else if (!core->ops->set_parent) ret = -EPERM;
    else if ((core->flags & CLK_SET_PARENT_GATE) && core->prepare_count) ret = -EBUSY;
    else if (parent) {
        for (unsigned int i = 0; i < core->num_parents; ++i) {
            if (clk_core_parent(core, i) != parent->core) continue;
            ret = clk_core_reparent(core, parent->core, i, true);
            break;
        }
    }
    mutex_unlock(&prepare_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(clk_set_parent);

unsigned long clk_get_rate(struct clk *clk)
{
    if (!clk) return 0;
    struct clk_core *core = clk->core;
    if (!(core->flags & CLK_GET_RATE_NOCACHE)) return READ_ONCE(core->rate);
    mutex_lock(&prepare_lock);
    if (core->hw) clk_core_recalc(core);
    unsigned long rate = core->rate;
    mutex_unlock(&prepare_lock);
    return rate;
}
EXPORT_SYMBOL_GPL(clk_get_rate);

long clk_get_accuracy(struct clk *clk)
{
    if (!clk) return 0;
    struct clk_core *core = clk->core;
    if (core->flags & CLK_GET_ACCURACY_NOCACHE) {
        mutex_lock(&prepare_lock);
        if (core->hw) clk_core_recalc(core);
        mutex_unlock(&prepare_lock);
    }
    return READ_ONCE(core->accuracy);
}
EXPORT_SYMBOL_GPL(clk_get_accuracy);

static long clk_core_round_rate(struct clk_core *core, unsigned long rate)
{
    if (!core->hw) return -ENODEV;
    unsigned long parent_rate = core->parent ? core->parent->rate : 0;
    if (core->ops->determine_rate) {
        struct clk_rate_request req = {
            .rate = rate, .max_rate = ~0UL, .best_parent_rate = parent_rate,
            .best_parent_hw = core->parent ? core->parent->hw : NULL,
        };
        int ret = core->ops->determine_rate(core->hw, &req);
        return ret ? (long)ret : (long)req.rate;
    }
    if (core->ops->round_rate) return core->ops->round_rate(core->hw, rate, &parent_rate);
    if (core->parent && (core->flags & CLK_SET_RATE_PARENT))
        return clk_core_round_rate(core->parent, rate);
    return core->rate;
}

long clk_round_rate(struct clk *clk, unsigned long rate)
{
    if (!clk) return 0;
    mutex_lock(&prepare_lock);
    long rounded = clk_core_round_rate(clk->core, rate);
    mutex_unlock(&prepare_lock);
    return rounded;
}
EXPORT_SYMBOL_GPL(clk_round_rate);

static int clk_core_set_rate(struct clk_core *core, unsigned long rate)
{
    long rounded = clk_core_round_rate(core, rate);
    if (rounded < 0) return rounded;
    if ((unsigned long)rounded == core->rate) return 0;
    if (core->prepare_count && (core->flags & CLK_SET_RATE_GATE)) return -EBUSY;
    if (!core->ops->set_rate) {
        if (core->parent && (core->flags & CLK_SET_RATE_PARENT))
            return clk_core_set_rate(core->parent, rate);
        return -EINVAL;
    }
    int ret = core->ops->set_rate(core->hw, rounded, core->parent ? core->parent->rate : 0);
    if (!ret) clk_core_recalc(core);
    return ret;
}

int clk_set_rate(struct clk *clk, unsigned long rate)
{
    if (!clk) return 0;
    mutex_lock(&prepare_lock);
    int ret = clk_core_set_rate(clk->core, rate);
    mutex_unlock(&prepare_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(clk_set_rate);
