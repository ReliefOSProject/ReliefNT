/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/irq_work.h>
#include <linux/export.h>
#include <asm/processor.h>
#include <reliefnt/smp.h>

static struct llist_head raised[SMP_MAX_CPUS], lazy[SMP_MAX_CPUS];
static struct irq_work *running[SMP_MAX_CPUS];

/** @brief Coalesce duplicate submissions and deliver one IPI on an empty-to-busy transition. */
bool irq_work_queue_on(struct irq_work *work, int cpu)
{
    if (cpu < 0 || cpu >= (int)SMP_MAX_CPUS || !smp_cpu_online(cpu)) return false;
    unsigned int old = __atomic_fetch_or(&work->node.u_flags, IRQ_WORK_PENDING, __ATOMIC_ACQ_REL);
    if (old & IRQ_WORK_PENDING) return false;
    struct llist_head *queue = old & IRQ_WORK_LAZY ? &lazy[cpu] : &raised[cpu];
    if (llist_add(&work->node.llist, queue) && !(old & IRQ_WORK_LAZY))
        arch_irq_work_raise_on(cpu);
    return true;
}

bool irq_work_queue(struct irq_work *work)
{
    return irq_work_queue_on(work, smp_current_cpu());
}
EXPORT_SYMBOL_GPL(irq_work_queue);

static void run_list(struct llist_head *queue, unsigned int cpu)
{
    struct llist_node *node, *next;
    llist_for_each_safe(node, next, llist_del_all(queue)) {
        struct irq_work *work = llist_entry(node, struct irq_work, node.llist);
        __atomic_store_n(&running[cpu], work, __ATOMIC_RELEASE);
        __atomic_fetch_and(&work->node.u_flags, ~IRQ_WORK_PENDING, __ATOMIC_ACQ_REL);
        work->func(work);
        /* The callback may have dropped the final reference to its storage. */
        __atomic_store_n(&running[cpu], NULL, __ATOMIC_RELEASE);
    }
}

void irq_work_run(void)
{
    unsigned int cpu = smp_current_cpu();
    run_list(&raised[cpu], cpu);
    run_list(&lazy[cpu], cpu);
}

void irq_work_tick(void)
{
    unsigned int cpu = smp_current_cpu();
    if (!llist_empty(&raised[cpu]) || !llist_empty(&lazy[cpu])) irq_work_run();
}

bool irq_work_is_busy(struct irq_work *work)
{
    if (__atomic_load_n(&work->node.u_flags, __ATOMIC_ACQUIRE) & IRQ_WORK_PENDING)
        return true;
    for (unsigned int i = 0; i < SMP_MAX_CPUS; ++i)
        if (__atomic_load_n(&running[i], __ATOMIC_ACQUIRE) == work) return true;
    return false;
}

void irq_work_sync(struct irq_work *work)
{
    while (irq_work_is_busy(work)) cpu_relax();
}
EXPORT_SYMBOL_GPL(irq_work_sync);
