/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/export.h>

struct devm_clk_state {
    struct clk *clk;
    void (*exit)(struct clk *);
};

static void devm_clk_release(struct device *dev, void *res)
{
    (void)dev;
    struct devm_clk_state *state = res;
    if (state->exit) state->exit(state->clk);
    clk_put(state->clk);
}

static int devm_clk_match(struct device *dev, void *res, void *data)
{
    (void)dev;
    return ((struct devm_clk_state *)res)->clk == data;
}

static struct clk *devm_clk_acquire(struct device *dev, const char *id, bool optional,
                                    int (*init)(struct clk *), void (*exit)(struct clk *))
{
    struct clk *clk = optional ? clk_get_optional(dev, id) : clk_get(dev, id);
    if (IS_ERR_OR_NULL(clk)) return clk;
    struct devm_clk_state *state = devres_alloc(devm_clk_release, sizeof(*state), GFP_KERNEL);
    if (!state) {
        clk_put(clk);
        return ERR_PTR(-ENOMEM);
    }
    int ret = init ? init(clk) : 0;
    if (ret) {
        devres_free(state);
        clk_put(clk);
        return ERR_PTR(ret);
    }
    state->clk = clk;
    state->exit = exit;
    devres_add(dev, state);
    return clk;
}

struct clk *devm_clk_get(struct device *dev, const char *id)
{
    return devm_clk_acquire(dev, id, false, NULL, NULL);
}
EXPORT_SYMBOL(devm_clk_get);

struct clk *devm_clk_get_optional(struct device *dev, const char *id)
{
    return devm_clk_acquire(dev, id, true, NULL, NULL);
}
EXPORT_SYMBOL(devm_clk_get_optional);

struct clk *devm_clk_get_prepared(struct device *dev, const char *id)
{
    return devm_clk_acquire(dev, id, false, clk_prepare, clk_unprepare);
}
EXPORT_SYMBOL_GPL(devm_clk_get_prepared);

struct clk *devm_clk_get_optional_prepared(struct device *dev, const char *id)
{
    return devm_clk_acquire(dev, id, true, clk_prepare, clk_unprepare);
}
EXPORT_SYMBOL_GPL(devm_clk_get_optional_prepared);

struct clk *devm_clk_get_enabled(struct device *dev, const char *id)
{
    return devm_clk_acquire(dev, id, false, clk_prepare_enable, clk_disable_unprepare);
}
EXPORT_SYMBOL_GPL(devm_clk_get_enabled);

struct clk *devm_clk_get_optional_enabled(struct device *dev, const char *id)
{
    return devm_clk_acquire(dev, id, true, clk_prepare_enable, clk_disable_unprepare);
}
EXPORT_SYMBOL_GPL(devm_clk_get_optional_enabled);

void devm_clk_put(struct device *dev, struct clk *clk)
{
    if (!IS_ERR_OR_NULL(clk)) devres_release(dev, devm_clk_release, devm_clk_match, clk);
}
EXPORT_SYMBOL(devm_clk_put);
