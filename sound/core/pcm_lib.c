/* SPDX-License-Identifier: Apache-2.0 */
#include <stdarg.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "pcm_internal.h"

static bool interval_param(int var)
{
    return var >= SNDRV_PCM_HW_PARAM_FIRST_INTERVAL && var <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL;
}

static int interval_empty(struct snd_interval *i)
{
    i->empty = 1;
    return -EINVAL;
}

/** Intersect two intervals. Open bounds exclude their endpoint even for integers. */
int snd_interval_refine(struct snd_interval *i, const struct snd_interval *v)
{
    struct snd_interval old = *i;
    if (i->empty || v->empty) return interval_empty(i);
    if (i->min < v->min) {
        i->min = v->min;
        i->openmin = v->openmin;
    } else if (i->min == v->min) i->openmin |= v->openmin;
    if (i->max > v->max) {
        i->max = v->max;
        i->openmax = v->openmax;
    } else if (i->max == v->max) i->openmax |= v->openmax;
    i->integer |= v->integer;
    if (i->integer) {
        if ((i->openmin && i->min == UINT_MAX) || (i->openmax && !i->max))
            return interval_empty(i);
        i->min += i->openmin;
        i->max -= i->openmax;
        i->openmin = i->openmax = 0;
    }
    if (i->min > i->max || (i->min == i->max && (i->openmin || i->openmax)))
        return interval_empty(i);
    if (i->min == i->max) i->integer = 1;
    return !!memcmp(&old, i, sizeof(old));
}
EXPORT_SYMBOL(snd_interval_refine);

int snd_interval_list(struct snd_interval *i, unsigned int count,
                      const unsigned int *list, unsigned int mask)
{
    struct snd_interval span = { .min = UINT_MAX };
    for (unsigned int j = 0; j < count; ++j) {
        if (mask && (j >= 32 || !(mask & (1U << j)))) continue;
        unsigned int n = list[j];
        if (n < i->min || n > i->max || (n == i->min && i->openmin) ||
            (n == i->max && i->openmax)) continue;
        if (n < span.min) span.min = n;
        if (n > span.max) span.max = n;
    }
    return snd_interval_refine(i, &span);
}
EXPORT_SYMBOL(snd_interval_list);

int snd_pcm_hw_rule_add(struct snd_pcm_runtime *runtime, unsigned int cond, int var,
                        snd_pcm_hw_rule_func_t func, void *private, int dep, ...)
{
    if (!runtime || !func) return -EINVAL;
    struct snd_pcm_hw_constraints *c = &runtime->hw_constraints;
    struct snd_pcm_hw_rule rule = { .cond = cond, .var = var, .func = func, .private = private };
    va_list args;
    va_start(args, dep);
    for (unsigned int i = 0; i < 5; ++i) {
        rule.deps[i] = dep;
        if (dep < 0 || i == 4) break;
        dep = va_arg(args, int);
    }
    va_end(args);
    if (dep >= 0) return -EINVAL;
    if (c->rules_num == c->rules_all) {
        if (c->rules_all > UINT_MAX - 16) return -ENOMEM;
        struct snd_pcm_hw_rule *new = kcalloc(c->rules_all + 16, sizeof(*new), GFP_KERNEL);
        if (!new) return -ENOMEM;
        if (c->rules_num) memcpy(new, c->rules, c->rules_num * sizeof(*new));
        kfree(c->rules);
        c->rules = new;
        c->rules_all += 16;
    }
    c->rules[c->rules_num++] = rule;
    return 0;
}
EXPORT_SYMBOL(snd_pcm_hw_rule_add);

int snd_pcm_hw_constraint_minmax(struct snd_pcm_runtime *r, snd_pcm_hw_param_t var,
                                 unsigned int min, unsigned int max)
{
    if (!interval_param(var)) return -EINVAL;
    struct snd_interval v = { .min = min, .max = max };
    return snd_interval_refine(constrs_interval(&r->hw_constraints, var), &v);
}
EXPORT_SYMBOL(snd_pcm_hw_constraint_minmax);

int snd_pcm_hw_constraint_integer(struct snd_pcm_runtime *r, snd_pcm_hw_param_t var)
{
    if (!interval_param(var)) return -EINVAL;
    struct snd_interval v = { .max = UINT_MAX, .integer = 1 };
    return snd_interval_refine(constrs_interval(&r->hw_constraints, var), &v);
}
EXPORT_SYMBOL(snd_pcm_hw_constraint_integer);

int snd_pcm_hw_constraint_mask64(struct snd_pcm_runtime *r, snd_pcm_hw_param_t var, u64 mask)
{
    if (var < SNDRV_PCM_HW_PARAM_FIRST_MASK || var > SNDRV_PCM_HW_PARAM_LAST_MASK) return -EINVAL;
    struct snd_mask *m = constrs_mask(&r->hw_constraints, var);
    struct snd_mask old = *m;
    m->bits[0] &= (u32)mask;
    m->bits[1] &= (u32)(mask >> 32);
    for (unsigned int i = 2; i < sizeof(m->bits) / sizeof(m->bits[0]); ++i) m->bits[i] = 0;
    return (m->bits[0] | m->bits[1]) ? !!memcmp(&old, m, sizeof(old)) : -EINVAL;
}
EXPORT_SYMBOL(snd_pcm_hw_constraint_mask64);

static int step_rule(struct snd_pcm_hw_params *p, struct snd_pcm_hw_rule *rule)
{
    struct snd_interval *i = hw_param_interval(p, rule->var);
    unsigned long step = (unsigned long)rule->private;
    u64 lo = (u64)i->min + i->openmin;
    if (i->openmax && !i->max) return interval_empty(i);
    u64 hi = i->max - i->openmax;
    lo = (lo + step - 1) / step * step;
    hi -= hi % step;
    if (lo > hi) return interval_empty(i);
    struct snd_interval v = { .min = lo, .max = hi, .integer = 1 };
    return snd_interval_refine(i, &v);
}

int snd_pcm_hw_constraint_step(struct snd_pcm_runtime *r, unsigned int cond,
                               snd_pcm_hw_param_t var, unsigned long step)
{
    if (!step || step > UINT_MAX || !interval_param(var)) return -EINVAL;
    return snd_pcm_hw_rule_add(r, cond, var, step_rule, (void *)step, var, -1);
}
EXPORT_SYMBOL(snd_pcm_hw_constraint_step);

static int list_rule(struct snd_pcm_hw_params *p, struct snd_pcm_hw_rule *rule)
{
    const struct snd_pcm_hw_constraint_list *l = rule->private;
    return snd_interval_list(hw_param_interval(p, rule->var), l->count, l->list, l->mask);
}

int snd_pcm_hw_constraint_list(struct snd_pcm_runtime *r, unsigned int cond,
                               snd_pcm_hw_param_t var, const struct snd_pcm_hw_constraint_list *list)
{
    if (!list || !list->list || !interval_param(var)) return -EINVAL;
    return snd_pcm_hw_rule_add(r, cond, var, list_rule, (void *)list, var, -1);
}
EXPORT_SYMBOL(snd_pcm_hw_constraint_list);

static int pow2_rule(struct snd_pcm_hw_params *p, struct snd_pcm_hw_rule *rule)
{
    unsigned int powers[32];
    for (unsigned int n = 0; n < 32; ++n) powers[n] = 1U << n;
    return snd_interval_list(hw_param_interval(p, rule->var), 32, powers, 0);
}

int snd_pcm_hw_constraint_pow2(struct snd_pcm_runtime *r, unsigned int cond, snd_pcm_hw_param_t var)
{
    if (!interval_param(var)) return -EINVAL;
    return snd_pcm_hw_rule_add(r, cond, var, pow2_rule, NULL, var, -1);
}
EXPORT_SYMBOL(snd_pcm_hw_constraint_pow2);

/* The PCM negotiation loop repeats this pass along with the frame/byte and
 * time relations until all ALSA masks and intervals stop changing. */
int snd_pcm_hw_apply_rules(struct snd_pcm_runtime *runtime, struct snd_pcm_hw_params *p)
{
    struct snd_pcm_hw_constraints *c = &runtime->hw_constraints;
    for (unsigned int i = 0; i < sizeof(p->masks) / sizeof(*p->masks); ++i) {
        struct snd_mask *m = &p->masks[i];
        unsigned int any = 0;
        for (unsigned int j = 0; j < sizeof(m->bits) / sizeof(*m->bits); ++j) {
            m->bits[j] &= c->masks[i].bits[j];
            any |= m->bits[j];
        }
        if (!any) return -EINVAL;
    }
    for (unsigned int i = 0; i < sizeof(p->intervals) / sizeof(*p->intervals); ++i)
        if (snd_interval_refine(&p->intervals[i], &c->intervals[i]) < 0) return -EINVAL;
    for (unsigned int i = 0; i < c->rules_num; ++i) {
        struct snd_pcm_hw_rule *rule = &c->rules[i];
        if (rule->cond && !(rule->cond & p->flags)) continue;
        int ret = rule->func(p, rule);
        if (ret < 0) return ret;
    }
    return 0;
}
