/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk-provider.h>
#include <linux/clkdev.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>

static LIST_HEAD(clocks);
static DEFINE_MUTEX(clocks_mutex);

/* Device-specific entries outrank a connection-only match. Keep registration
 * order for ties, allowing a board to supply a fallback with NULL IDs. */
struct clk *clk_get_sys(const char *dev_id, const char *con_id)
{
    struct clk_lookup *entry, *best = NULL;
    int best_score = -1;
    mutex_lock(&clocks_mutex);
    list_for_each_entry(entry, &clocks, node) {
        if (entry->dev_id && (!dev_id || strcmp(entry->dev_id, dev_id))) continue;
        if (entry->con_id && (!con_id || strcmp(entry->con_id, con_id))) continue;
        int score = (entry->dev_id ? 2 : 0) + !!entry->con_id;
        if (score > best_score) {
            best_score = score;
            best = entry;
        }
    }
    struct clk *clk = best ? clk_hw_get_clk(best->clk_hw, con_id) : ERR_PTR(-ENOENT);
    mutex_unlock(&clocks_mutex);
    return clk;
}
EXPORT_SYMBOL(clk_get_sys);

struct clk *clk_get(struct device *dev, const char *id)
{
    return clk_get_sys(dev ? dev_name(dev) : NULL, id);
}
EXPORT_SYMBOL(clk_get);

void clkdev_add(struct clk_lookup *cl)
{
    if (!cl->clk_hw) cl->clk_hw = __clk_get_hw(cl->clk);
    mutex_lock(&clocks_mutex);
    list_add_tail(&cl->node, &clocks);
    mutex_unlock(&clocks_mutex);
}
EXPORT_SYMBOL(clkdev_add);

void clkdev_add_table(struct clk_lookup *table, size_t num)
{
    for (size_t i = 0; i < num; ++i) clkdev_add(&table[i]);
}
EXPORT_SYMBOL(clkdev_add_table);

static struct clk_lookup *clkdev_alloc(struct clk_hw *hw, const char *id, const char *fmt, va_list args)
{
    if (IS_ERR_OR_NULL(hw)) return NULL;
    struct clk_lookup *cl = kzalloc(sizeof(*cl), GFP_KERNEL);
    if (!cl) return NULL;
    cl->clk_hw = hw;
    if (id) {
        cl->con_id = kstrdup(id, GFP_KERNEL);
        if (!cl->con_id) goto fail;
    }
    if (fmt) {
        cl->dev_id = kvasprintf(GFP_KERNEL, fmt, args);
        if (!cl->dev_id) goto fail;
    }
    clkdev_add(cl);
    return cl;
fail:
    kfree(cl->con_id);
    kfree(cl);
    return NULL;
}

struct clk_lookup *clkdev_hw_create(struct clk_hw *hw, const char *id, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    struct clk_lookup *cl = clkdev_alloc(hw, id, fmt, args);
    va_end(args);
    return cl;
}
EXPORT_SYMBOL(clkdev_hw_create);

struct clk_lookup *clkdev_create(struct clk *clk, const char *id, const char *fmt, ...)
{
    if (IS_ERR_OR_NULL(clk)) return NULL;
    va_list args;
    va_start(args, fmt);
    struct clk_lookup *cl = clkdev_alloc(__clk_get_hw(clk), id, fmt, args);
    va_end(args);
    return cl;
}
EXPORT_SYMBOL(clkdev_create);

void clkdev_drop(struct clk_lookup *cl)
{
    if (!cl) return;
    mutex_lock(&clocks_mutex);
    list_del(&cl->node);
    mutex_unlock(&clocks_mutex);
    kfree(cl->con_id);
    kfree(cl->dev_id);
    kfree(cl);
}
EXPORT_SYMBOL(clkdev_drop);

static struct clk_lookup *clkdev_create_lookup(struct clk_hw *hw, const char *id, const char *dev_id)
{
    return dev_id ? clkdev_hw_create(hw, id, "%s", dev_id) : clkdev_hw_create(hw, id, NULL);
}

int clk_hw_register_clkdev(struct clk_hw *hw, const char *id, const char *dev_id)
{
    if (IS_ERR(hw)) return PTR_ERR(hw);
    return clkdev_create_lookup(hw, id, dev_id) ? 0 : -ENOMEM;
}
EXPORT_SYMBOL(clk_hw_register_clkdev);

int clk_register_clkdev(struct clk *clk, const char *id, const char *dev_id)
{
    return IS_ERR(clk) ? PTR_ERR(clk) : clk_hw_register_clkdev(__clk_get_hw(clk), id, dev_id);
}
EXPORT_SYMBOL(clk_register_clkdev);

static void devm_clkdev_drop(void *data) { clkdev_drop(data); }

int devm_clk_hw_register_clkdev(struct device *dev, struct clk_hw *hw,
                                const char *con_id, const char *dev_id)
{
    if (IS_ERR(hw)) return PTR_ERR(hw);
    struct clk_lookup *lookup = clkdev_create_lookup(hw, con_id, dev_id);
    if (!lookup) return -ENOMEM;
    return devm_add_action_or_reset(dev, devm_clkdev_drop, lookup);
}
EXPORT_SYMBOL(devm_clk_hw_register_clkdev);

int clk_add_alias(const char *alias, const char *alias_dev_name, const char *id, struct device *dev)
{
    struct clk *clk = clk_get(dev, id);
    if (IS_ERR(clk)) return PTR_ERR(clk);
    int ret = clk_register_clkdev(clk, alias, alias_dev_name);
    clk_put(clk);
    return ret;
}
EXPORT_SYMBOL(clk_add_alias);
