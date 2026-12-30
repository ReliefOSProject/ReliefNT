/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/irqflags.h>
#include "internals.h"
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <asm/processor.h>

enum { IRQTF_RUNTHREAD };

static irqreturn_t irq_default_primary_handler(int irq, void *dev_id)
{
    (void)irq;
    (void)dev_id;
    return IRQ_WAKE_THREAD;
}

static void wake_irq_thread(struct irq_desc *desc, struct irqaction *action)
{
    if (!action->thread) return;
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    if (!test_and_set_bit(IRQTF_RUNTHREAD, &action->thread_flags)) {
        atomic_inc(&desc->threads_active);
        if (action->thread_mask) {
            if (!desc->threads_oneshot) irq_mask_desc(desc);
            desc->threads_oneshot |= action->thread_mask;
        }
        wake_up_process(action->thread);
    }
    spin_unlock_irqrestore(&irq_lock, flags);
}

void irq_wake_thread(unsigned int irq, void *dev_id)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *desc = irq_desc_lookup(irq);
    struct irqaction *action = desc ? desc->action : NULL;
    while (action && action->dev_id != dev_id) action = action->next;
    if (action) ++desc->active;
    spin_unlock_irqrestore(&irq_lock, flags);
    if (action) {
        wake_irq_thread(desc, action);
        spin_lock_irqsave(&irq_lock, flags);
        --desc->active;
        spin_unlock_irqrestore(&irq_lock, flags);
    }
}
EXPORT_SYMBOL_GPL(irq_wake_thread);

static void replay_irq(unsigned int irq)
{
    unsigned long flags;
    local_irq_save(flags);
    generic_handle_irq(irq);
    local_irq_restore(flags);
}

static int irq_thread(void *data)
{
    struct irqaction *action = data;
    struct irq_desc *desc = irq_to_desc(action->irq);
    for (;;) {
        wait_event(desc->wait_for_threads, kthread_should_stop() ||
                   test_bit(IRQTF_RUNTHREAD, &action->thread_flags));
        if (kthread_should_stop()) break;
        if (!test_and_clear_bit(IRQTF_RUNTHREAD, &action->thread_flags)) continue;
        if (module_execution_get(desc->owner)) {
            action->thread_fn(action->irq, action->dev_id);
            module_execution_put(desc->owner);
        }
        unsigned long flags;
        bool replay = false;
        spin_lock_irqsave(&irq_lock, flags);
        if (action->thread_mask && !test_bit(IRQTF_RUNTHREAD, &action->thread_flags)) {
            desc->threads_oneshot &= ~action->thread_mask;
            if (desc->action && !desc->depth && !desc->threads_oneshot) {
                irq_unmask_desc(desc);
                replay = desc->pending;
                desc->pending = false;
            }
        }
        spin_unlock_irqrestore(&irq_lock, flags);
        if (replay) replay_irq(action->irq);
        if (atomic_dec_and_test(&desc->threads_active)) wake_up_all(&desc->wait_for_threads);
    }
    return 0;
}

/* The dispatch pin keeps every unlinked action alive until synchronize_irq.
 * A shared line must visit all handlers even if the first one claimed it. */
void handle_irq_event(struct irq_desc *desc)
{
    if (!module_execution_get(desc->owner)) return;
    bool handled = false;
    for (struct irqaction *a = READ_ONCE(desc->action); a; a = READ_ONCE(a->next)) {
        irqreturn_t result = a->handler(a->irq, a->dev_id);
        if (result == IRQ_WAKE_THREAD) wake_irq_thread(desc, a);
        if (result != IRQ_NONE) handled = true;
    }
    __atomic_fetch_add(&desc->irq_count, 1, __ATOMIC_RELAXED);
    if (!handled) {
        __atomic_fetch_add(&desc->irqs_unhandled, 1, __ATOMIC_RELAXED);
        WRITE_ONCE(desc->last_unhandled, jiffies);
    }
    module_execution_put(desc->owner);
}

/* Called with irq_lock held. Restoring the mask must never re-enable a
 * disabled line, a pending oneshot thread or an unclaimed descriptor. */
static int __irq_set_trigger(struct irq_desc *desc, unsigned long type)
{
    struct irq_data *data = &desc->irq_data;
    const struct irq_chip *chip = data->chip;
    if (!chip || !chip->irq_set_type) return 0;
    bool mask = (chip->flags & IRQCHIP_SET_TYPE_MASKED) && desc->action &&
                !desc->depth && !desc->threads_oneshot;
    if (mask) irq_mask_desc(desc);
    type &= IRQ_TYPE_SENSE_MASK;
    int ret = chip->irq_set_type(data, type);
    if (ret == IRQ_SET_MASK_OK || ret == IRQ_SET_MASK_OK_DONE)
        irqd_set_trigger_type(data, type);
    if (ret == IRQ_SET_MASK_OK || ret == IRQ_SET_MASK_OK_DONE || ret == IRQ_SET_MASK_OK_NOCOPY) {
        data->common->state_use_accessors &= ~IRQD_LEVEL;
        if (irqd_get_trigger_type(data) & IRQ_TYPE_LEVEL_MASK)
            data->common->state_use_accessors |= IRQD_LEVEL;
        ret = 0;
    }
    if (mask) irq_unmask_desc(desc);
    return ret;
}

/** @brief Program the chip trigger and update descriptor state on success. */
int irq_set_irq_type(unsigned int irq, unsigned int type)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *desc = irq_desc_lookup(irq);
    int ret = !desc || desc->retiring ? -EINVAL : __irq_set_trigger(desc, type);
    spin_unlock_irqrestore(&irq_lock, flags);
    return ret;
}
EXPORT_SYMBOL(irq_set_irq_type);

int can_request_irq(unsigned int irq, unsigned long irqflags)
{
    unsigned long state;
    spin_lock_irqsave(&irq_lock, state);
    struct irq_desc *d = irq_desc_lookup(irq);
    int allowed = d && !d->retiring && !d->draining &&
                  (!d->action || (irqflags & d->action->flags & IRQF_SHARED));
    spin_unlock_irqrestore(&irq_lock, state);
    return allowed;
}
EXPORT_SYMBOL_GPL(can_request_irq);

int request_threaded_irq(unsigned int irq, irq_handler_t handler, irq_handler_t thread_fn,
                         unsigned long flags, const char *name, void *dev_id)
{
    if ((!handler && !thread_fn) || ((flags & IRQF_SHARED) && (!dev_id || (flags & IRQF_NO_AUTOEN))) ||
        ((flags & IRQF_COND_SUSPEND) && (!(flags & IRQF_SHARED) || (flags & IRQF_NO_SUSPEND))) ||
        (thread_fn && (flags & IRQF_NO_THREAD))) return -EINVAL;
    if (!handler && !(flags & IRQF_ONESHOT)) return -EINVAL;
    struct irq_desc *d = irq_to_desc(irq);
    if (!d) return -EINVAL;
    struct irqaction *a = kzalloc(sizeof(*a), GFP_KERNEL);
    if (!a) return -ENOMEM;
    a->irq = irq;
    a->handler = handler ? handler : irq_default_primary_handler;
    a->thread_fn = thread_fn;
    a->flags = flags;
    a->name = name;
    a->dev_id = dev_id;
    if (thread_fn) {
        a->thread = kthread_create(irq_thread, a, "irq/%u-%s", irq, name ? name : "");
        if (IS_ERR(a->thread)) {
            int rc = PTR_ERR(a->thread);
            kfree(a);
            return rc;
        }
    }

    int rc = -EBUSY;
    unsigned long state, used = 0;
    mutex_lock(&d->request_mutex);
    spin_lock_irqsave(&irq_lock, state);
    if (d->retiring || d->draining) goto unlock;
    if (!(a->flags & IRQF_TRIGGER_MASK))
        a->flags |= irqd_get_trigger_type(&d->irq_data);
    struct irqaction **tail = &d->action;
    if (*tail && ((*tail)->flags & IRQF_ONESHOT) && (flags & IRQF_COND_ONESHOT))
        a->flags |= IRQF_ONESHOT;
    for (; *tail; tail = &(*tail)->next) {
        struct irqaction *other = *tail;
        if (!(other->flags & flags & IRQF_SHARED) || other->dev_id == dev_id ||
            ((other->flags ^ a->flags) & (IRQF_TRIGGER_MASK | IRQF_ONESHOT | IRQF_PERCPU)))
            goto unlock;
        used |= other->thread_mask;
    }
    if ((a->flags & IRQF_ONESHOT) && thread_fn) {
        if (used == ~0UL) goto unlock;
        a->thread_mask = 1UL << __builtin_ctzl(~used);
    }
    bool first = !d->action;
    if (first && d->irq_data.chip && d->irq_data.chip->irq_request_resources) {
        rc = d->irq_data.chip->irq_request_resources(&d->irq_data);
        if (rc) goto unlock;
    }
    if (first && (a->flags & IRQF_TRIGGER_MASK)) {
        rc = __irq_set_trigger(d, a->flags);
        if (rc) {
            if (d->irq_data.chip && d->irq_data.chip->irq_release_resources)
                d->irq_data.chip->irq_release_resources(&d->irq_data);
            goto unlock;
        }
    }
    WRITE_ONCE(*tail, a);
    if (first) {
        d->irq_common_data.state_use_accessors &= ~(IRQD_NO_BALANCING | IRQD_PER_CPU);
        if (flags & IRQF_NOBALANCING) d->irq_common_data.state_use_accessors |= IRQD_NO_BALANCING;
        if (flags & IRQF_PERCPU) d->irq_common_data.state_use_accessors |= IRQD_PER_CPU;
        d->depth = !!(flags & IRQF_NO_AUTOEN);
        if (!d->depth) irq_unmask_desc(d);
    }
    rc = 0;
unlock:
    spin_unlock_irqrestore(&irq_lock, state);
    if (!rc) {
        register_irq_proc(irq, d);
        register_handler_proc(irq, a);
    }
    mutex_unlock(&d->request_mutex);
    if (rc) {
        if (a->thread) kthread_stop(a->thread);
        kfree(a);
    }
    return rc;
}
EXPORT_SYMBOL(request_threaded_irq);

void disable_irq_nosync(unsigned int irq)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    if (d && d->action && !d->retiring && !d->depth++) irq_mask_desc(d);
    spin_unlock_irqrestore(&irq_lock, flags);
}
EXPORT_SYMBOL(disable_irq_nosync);

static bool wait_hardirq(struct irq_desc *desc)
{
    unsigned long flags;
    for (;;) {
        spin_lock_irqsave(&irq_lock, flags);
        bool busy = desc->active != 0;
        bool threaded = atomic_read(&desc->threads_active) != 0;
        spin_unlock_irqrestore(&irq_lock, flags);
        if (!busy) return !threaded;
        cpu_relax();
    }
}

void synchronize_irq(unsigned int irq)
{
    struct irq_desc *d = irq_to_desc(irq);
    if (d && !wait_hardirq(d))
        wait_event(d->wait_for_threads, !atomic_read(&d->threads_active));
}
EXPORT_SYMBOL(synchronize_irq);

void disable_irq(unsigned int irq)
{
    disable_irq_nosync(irq);
    synchronize_irq(irq);
}
EXPORT_SYMBOL(disable_irq);

bool disable_hardirq(unsigned int irq)
{
    disable_irq_nosync(irq);
    struct irq_desc *d = irq_to_desc(irq);
    return d && wait_hardirq(d);
}
EXPORT_SYMBOL_GPL(disable_hardirq);

void enable_irq(unsigned int irq)
{
    unsigned long flags;
    bool replay = false;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    if (d && d->action && !d->retiring && d->depth && !--d->depth && !d->threads_oneshot) {
        replay = d->pending;
        d->pending = false;
        irq_unmask_desc(d);
    }
    spin_unlock_irqrestore(&irq_lock, flags);
    if (replay) replay_irq(irq);
}
EXPORT_SYMBOL(enable_irq);

const void *free_irq(unsigned int irq, void *dev_id)
{
    struct irq_desc *d = irq_to_desc(irq);
    if (!d) return NULL;
    unsigned long flags;
    mutex_lock(&d->request_mutex);
    spin_lock_irqsave(&irq_lock, flags);
    struct irqaction **link = &d->action;
    while (*link && (*link)->dev_id != dev_id) link = &(*link)->next;
    struct irqaction *a = *link;
    if (!a || d->retiring) {
        spin_unlock_irqrestore(&irq_lock, flags);
        mutex_unlock(&d->request_mutex);
        return NULL;
    }
    WRITE_ONCE(*link, a->next);
    d->draining = true;
    if (!d->action) {
        irq_mask_desc(d);
        d->depth = 1;
        d->pending = false;
    }
    spin_unlock_irqrestore(&irq_lock, flags);
    unregister_handler_proc(irq, a);
    synchronize_irq(irq);
    if (a->thread) kthread_stop(a->thread);
    spin_lock_irqsave(&irq_lock, flags);
    if (!d->action && d->irq_data.chip && d->irq_data.chip->irq_release_resources)
        d->irq_data.chip->irq_release_resources(&d->irq_data);
    d->draining = false;
    spin_unlock_irqrestore(&irq_lock, flags);
    mutex_unlock(&d->request_mutex);
    const char *name = a->name;
    kfree(a);
    return name;
}
EXPORT_SYMBOL(free_irq);
