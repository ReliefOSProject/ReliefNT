/* SPDX-License-Identifier: Apache-2.0 */
#include "internals.h"

cpumask_var_t irq_default_affinity = { { .bits = { [0 ... BITS_TO_LONGS(NR_CPUS) - 1] = ~0UL } } };
EXPORT_SYMBOL_GPL(irq_default_affinity);

unsigned int irq_calc_affinity_vectors(unsigned int minvec, unsigned int maxvec,
                                       const struct irq_affinity *affd)
{
    unsigned int reserved = affd->pre_vectors + affd->post_vectors;
    if (reserved > minvec || maxvec < minvec) return 0;
    if (affd->calc_sets) return maxvec;
    unsigned int total = reserved + num_possible_cpus();
    return total < maxvec ? total : maxvec;
}

struct irq_affinity_desc *irq_create_affinity_masks(unsigned int nvecs, struct irq_affinity *affd)
{
    unsigned int reserved = affd->pre_vectors + affd->post_vectors;
    unsigned int spread = nvecs > reserved ? nvecs - reserved : 0;
    if (affd->calc_sets) affd->calc_sets(affd, spread);
    else {
        affd->nr_sets = 1;
        affd->set_size[0] = spread;
    }
    if (!spread || affd->nr_sets > IRQ_AFFINITY_MAX_SETS) return NULL;
    struct irq_affinity_desc *masks = kcalloc(nvecs, sizeof(*masks), GFP_KERNEL);
    if (!masks) return NULL;
    unsigned int start = affd->pre_vectors;
    for (unsigned int i = 0; i < nvecs; ++i) cpumask_copy(&masks[i].mask, cpu_possible_mask);
    for (unsigned int set = 0; set < affd->nr_sets; ++set) {
        unsigned int n = affd->set_size[set];
        if (!n) continue;
        if (n > nvecs - affd->post_vectors - start) { kfree(masks); return NULL; }
        for (unsigned int j = 0; j < n; ++j) {
            struct irq_affinity_desc *a = masks + start + j;
            cpumask_clear(&a->mask);
            for (unsigned int cpu = j % nr_cpu_ids; cpu < nr_cpu_ids; cpu += n)
                cpumask_set_cpu(cpu, &a->mask);
            a->is_managed = 1;
        }
        start += n;
    }
    return masks;
}

int irq_can_set_affinity(unsigned int irq)
{
    struct irq_data *data = irq_get_irq_data(irq);
    return data && irqd_can_balance(data) && data->chip && data->chip->irq_set_affinity;
}
EXPORT_SYMBOL_GPL(irq_can_set_affinity);

static int set_affinity(unsigned int irq, const struct cpumask *mask, bool force)
{
    if (!mask || cpumask_empty(mask) || (!force && !cpumask_intersects(mask, cpu_online_mask)))
        return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *desc = irq_desc_lookup(irq);
    int rc = -EINVAL;
    if (desc && !desc->retiring) {
        struct irq_data *data = &desc->irq_data;
        if (data->chip && data->chip->irq_set_affinity) {
            rc = data->chip->irq_set_affinity(data, mask, force);
            if (rc >= 0) {
                if (rc != IRQ_SET_MASK_OK_NOCOPY) cpumask_copy(data->common->affinity, mask);
                rc = 0;
            }
        }
    }
    spin_unlock_irqrestore(&irq_lock, flags);
    return rc;
}

int irq_set_affinity(unsigned int irq, const struct cpumask *mask)
{
    return set_affinity(irq, mask, false);
}
EXPORT_SYMBOL_GPL(irq_set_affinity);

int irq_force_affinity(unsigned int irq, const struct cpumask *mask)
{
    return set_affinity(irq, mask, true);
}
EXPORT_SYMBOL_GPL(irq_force_affinity);

/** @brief Store a borrowed hint. The driver clears it before freeing the mask. */
int __irq_apply_affinity_hint(unsigned int irq, const struct cpumask *mask, bool setaffinity)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *desc = irq_desc_lookup(irq);
    bool valid = desc && !desc->retiring;
    if (valid) desc->affinity_hint = mask;
    spin_unlock_irqrestore(&irq_lock, flags);
    if (!valid) return -EINVAL;
    if (setaffinity && mask) irq_set_affinity(irq, mask);
    return 0;
}
EXPORT_SYMBOL_GPL(__irq_apply_affinity_hint);

/** @brief Route managed vectors to their assigned processor after AP startup. */
int irq_affinity_online_cpu(unsigned int cpu)
{
    unsigned int irq;
    for_each_active_irq(irq) {
        unsigned long flags;
        spin_lock_irqsave(&irq_lock, flags);
        struct irq_desc *desc = irq_desc_lookup(irq);
        if (desc && !desc->retiring && !desc->draining && desc->action) {
            struct irq_data *data = &desc->irq_data;
            const struct cpumask *mask = irq_data_get_affinity_mask(data);
            if (irqd_affinity_is_managed(data) && cpumask_test_cpu(cpu, mask) &&
                !cpumask_intersects(mask, irq_data_get_effective_affinity_mask(data)) &&
                data->chip && data->chip->irq_set_affinity)
                data->chip->irq_set_affinity(data, mask, false);
        }
        spin_unlock_irqrestore(&irq_lock, flags);
    }
    return 0;
}
