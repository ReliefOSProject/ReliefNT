/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_CLK_H
#define __LINUX_CLK_H
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/types.h>

struct device;
struct clk;
struct clk_bulk_data {
    const char *id;
    struct clk *clk;
};

struct clk *clk_get(struct device *dev, const char *id);
struct clk *clk_get_sys(const char *dev_id, const char *con_id);
void clk_put(struct clk *clk);
static inline struct clk *clk_get_optional(struct device *dev, const char *id)
{
    struct clk *clk = clk_get(dev, id);
    return clk == ERR_PTR(-ENOENT) ? NULL : clk;
}
struct clk *devm_clk_get(struct device *dev, const char *id);
struct clk *devm_clk_get_optional(struct device *dev, const char *id);
struct clk *devm_clk_get_prepared(struct device *dev, const char *id);
struct clk *devm_clk_get_optional_prepared(struct device *dev, const char *id);
struct clk *devm_clk_get_enabled(struct device *dev, const char *id);
struct clk *devm_clk_get_optional_enabled(struct device *dev, const char *id);
void devm_clk_put(struct device *dev, struct clk *clk);
int clk_prepare(struct clk *clk);
void clk_unprepare(struct clk *clk);
int clk_enable(struct clk *clk);
void clk_disable(struct clk *clk);
unsigned long clk_get_rate(struct clk *clk);
long clk_get_accuracy(struct clk *clk);
long clk_round_rate(struct clk *clk, unsigned long rate);
int clk_set_rate(struct clk *clk, unsigned long rate);
struct clk *clk_get_parent(struct clk *clk);
int clk_set_parent(struct clk *clk, struct clk *parent);
bool clk_is_match(const struct clk *a, const struct clk *b);

static inline int clk_prepare_enable(struct clk *clk)
{
    int ret = clk_prepare(clk);
    if (ret) return ret;
    ret = clk_enable(clk);
    if (ret) clk_unprepare(clk);
    return ret;
}
static inline void clk_disable_unprepare(struct clk *clk)
{
    clk_disable(clk);
    clk_unprepare(clk);
}

int clk_bulk_get(struct device *dev, int num_clks, struct clk_bulk_data *clks);
int clk_bulk_get_optional(struct device *dev, int num_clks, struct clk_bulk_data *clks);
void clk_bulk_put(int num_clks, struct clk_bulk_data *clks);
int clk_bulk_prepare(int num_clks, const struct clk_bulk_data *clks);
void clk_bulk_unprepare(int num_clks, const struct clk_bulk_data *clks);
int clk_bulk_enable(int num_clks, const struct clk_bulk_data *clks);
void clk_bulk_disable(int num_clks, const struct clk_bulk_data *clks);
int devm_clk_bulk_get(struct device *dev, int num_clks, struct clk_bulk_data *clks);
int devm_clk_bulk_get_optional(struct device *dev, int num_clks, struct clk_bulk_data *clks);
static inline int clk_bulk_prepare_enable(int num_clks, const struct clk_bulk_data *clks)
{
    int ret = clk_bulk_prepare(num_clks, clks);
    if (ret) return ret;
    ret = clk_bulk_enable(num_clks, clks);
    if (ret) clk_bulk_unprepare(num_clks, clks);
    return ret;
}
static inline void clk_bulk_disable_unprepare(int num_clks, const struct clk_bulk_data *clks)
{
    clk_bulk_disable(num_clks, clks);
    clk_bulk_unprepare(num_clks, clks);
}
#endif
