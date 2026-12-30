/* SPDX-License-Identifier: Apache-2.0 */
#include "internals.h"
#include <asm/processor.h>

DEFINE_SPINLOCK(irq_lock);
#include <linux/kernel_stat.h>

int nr_irqs;
EXPORT_SYMBOL_GPL(nr_irqs);
static struct irq_desc *descs;

struct irq_desc *irq_desc_lookup(unsigned int irq)
{
    for (struct irq_desc *d = descs; d; d = d->next)
        if (d->irq_data.irq == irq) return d;
    return NULL;
}

int __irq_alloc_descs(int irq, unsigned int from, unsigned int count, int node,
                      struct module *owner, const struct irq_affinity_desc *affinity)
{
    if (!count || (irq >= 0 && from > (unsigned int)irq)) return -EINVAL;
    unsigned int first = irq < 0 ? from : (unsigned int)irq;
    if (first > INT32_MAX || count - 1 > INT32_MAX - first) return -ENOSPC;
    struct irq_desc *batch = NULL;
    int rc = -ENOMEM;
    for (unsigned int i = 0; i < count; ++i) {
        struct irq_desc *d = kzalloc(sizeof(*d), GFP_KERNEL);
        if (!d) goto fail;
        d->next = batch;
        batch = d;
    }
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    for (unsigned int i = 0; i < count;) {
        if (!irq_desc_lookup(first + i)) { ++i; continue; }
        if (irq >= 0) { rc = -EEXIST; goto unlock; }
        first += i + 1;
        if (first > INT32_MAX || count - 1 > INT32_MAX - first) { rc = -ENOSPC; goto unlock; }
        i = 0;
    }
    for (unsigned int i = 0; i < count; ++i) {
        struct irq_desc *d = batch;
        batch = d->next;
        d->irq_data.irq = first + i;
        d->irq_data.hwirq = first + i;
        d->irq_common_data.node = node;
        d->irq_data.common = &d->irq_common_data;
        const struct cpumask *mask = affinity ? &affinity[i].mask : irq_default_affinity;
        if (affinity && affinity[i].is_managed)
            d->irq_common_data.state_use_accessors |= IRQD_AFFINITY_MANAGED;
        cpumask_copy(d->irq_common_data.affinity, mask);
        cpumask_and(d->irq_common_data.effective_affinity, mask, cpu_online_mask);
        d->handle_irq = handle_simple_irq;
        init_waitqueue_head(&d->wait_for_threads);
        mutex_init(&d->request_mutex);
        atomic_set(&d->threads_active, 0);
        d->owner = owner;
        d->depth = 1;
        d->next = descs;
        descs = d;
    }
    if (first + count > (unsigned int)nr_irqs) WRITE_ONCE(nr_irqs, (int)(first + count));
    rc = first;
unlock:
    spin_unlock_irqrestore(&irq_lock, flags);
fail:
    while (batch) {
        struct irq_desc *d = batch;
        batch = batch->next;
        kfree(d);
    }
    return rc;
}
EXPORT_SYMBOL(__irq_alloc_descs);

/* The bus owns the descriptor until irq_free_descs(). */
struct irq_data *irq_get_irq_data(unsigned int irq)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    struct irq_data *data = d && !d->retiring ? &d->irq_data : NULL;
    spin_unlock_irqrestore(&irq_lock, flags);
    return data;
}
EXPORT_SYMBOL_GPL(irq_get_irq_data);

void irq_free_descs(unsigned int from, unsigned int count)
{
    for (unsigned int i = 0; i < count; ++i) {
        unsigned long flags;
        spin_lock_irqsave(&irq_lock, flags);
        struct irq_desc *d = irq_desc_lookup(from + i);
        if (!d || d->retiring) {
            spin_unlock_irqrestore(&irq_lock, flags);
            continue;
        }
        if (d->action) {
            spin_unlock_irqrestore(&irq_lock, flags);
            continue;
        }
        d->retiring = true;
        while (d->active || d->draining) {
            spin_unlock_irqrestore(&irq_lock, flags);
            cpu_relax();
            spin_lock_irqsave(&irq_lock, flags);
        }
        struct irq_desc **link = &descs;
        while (*link != d) link = &(*link)->next;
        *link = d->next;
        spin_unlock_irqrestore(&irq_lock, flags);
        unregister_irq_proc(from + i, d);
        mutex_destroy(&d->request_mutex);
        kfree(d);
    }
}
EXPORT_SYMBOL(irq_free_descs);

struct irq_desc *irq_to_desc(unsigned int irq)
{
    struct irq_data *data = irq_get_irq_data(irq);
    return data ? irq_data_to_desc(data) : NULL;
}
EXPORT_SYMBOL_GPL(irq_to_desc);

/** @brief Pin the descriptor through the entire interrupt flow handler. */
int generic_handle_irq(unsigned int irq)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    if (!d || d->retiring || !d->handle_irq) {
        spin_unlock_irqrestore(&irq_lock, flags);
        return -EINVAL;
    }
    ++d->active;
    spin_unlock_irqrestore(&irq_lock, flags);
    generic_handle_irq_desc(d);
    spin_lock_irqsave(&irq_lock, flags);
    --d->active;
    spin_unlock_irqrestore(&irq_lock, flags);
    return 0;
}
EXPORT_SYMBOL(generic_handle_irq);

unsigned int irq_get_next_irq(unsigned int offset)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    unsigned int next = nr_irqs;
    for (struct irq_desc *d = descs; d; d = d->next) {
        unsigned int irq = d->irq_data.irq;
        if (!d->retiring && irq >= offset && irq < next) next = irq;
    }
    spin_unlock_irqrestore(&irq_lock, flags);
    return next;
}
EXPORT_SYMBOL_GPL(irq_get_next_irq);

unsigned int kstat_irqs_cpu(unsigned int irq, int cpu)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    unsigned int count = d ? irq_desc_kstat_cpu(d, cpu) : 0;
    spin_unlock_irqrestore(&irq_lock, flags);
    return count;
}
EXPORT_SYMBOL_GPL(kstat_irqs_cpu);

unsigned int kstat_irqs_usr(unsigned int irq)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    unsigned int count = d ? READ_ONCE(d->tot_count) : 0;
    spin_unlock_irqrestore(&irq_lock, flags);
    return count;
}

int generic_handle_irq_safe(unsigned int irq)
{
    unsigned long flags;
    local_irq_save(flags);
    int ret = generic_handle_irq(irq);
    local_irq_restore(flags);
    return ret;
}
EXPORT_SYMBOL_GPL(generic_handle_irq_safe);
