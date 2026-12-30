/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include <linux/irqflags.h>
#include <linux/export.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <reliefnt/smp.h>

/* Non-preemptible RCU. Each outermost section changes the CPU's sequence
 * twice. Odd sequences denote readers. New readers cannot extend an older
 * grace period and nested interrupt handlers share their interrupted reader. */
static struct rcu_reader {
    u64 seq;
    unsigned int nesting;
} __attribute__((aligned(64))) readers[SMP_MAX_CPUS];

static struct rcu_reader *local_reader(void)
{
    unsigned int cpu = smp_current_cpu();
    return &readers[cpu < SMP_MAX_CPUS ? cpu : 0];
}

/** @brief Enter a non-sleeping, nestable read-side critical section. */
void rcu_read_lock(void)
{
    unsigned long flags;
    local_irq_save(flags);
    preempt_disable();
    struct rcu_reader *reader = local_reader();
    if (!reader->nesting++)
        __atomic_add_fetch(&reader->seq, 1, __ATOMIC_SEQ_CST);
    local_irq_restore(flags);
}
EXPORT_SYMBOL(rcu_read_lock);

/** @brief Publish completion of all accesses in the outermost section. */
void rcu_read_unlock(void)
{
    unsigned long flags;
    local_irq_save(flags);
    struct rcu_reader *reader = local_reader();
    if (!--reader->nesting)
        __atomic_add_fetch(&reader->seq, 1, __ATOMIC_SEQ_CST);
    preempt_enable();
    local_irq_restore(flags);
}
EXPORT_SYMBOL(rcu_read_unlock);

/** @brief Test whether the local CPU is inside a read-side section. */
int rcu_read_lock_held(void)
{
    return __atomic_load_n(&local_reader()->nesting, __ATOMIC_RELAXED) != 0;
}
EXPORT_SYMBOL(rcu_read_lock_held);

/** @brief Wait only for readers that could have seen a retired pointer.
 * May be called in task context outside a read section. A contended grace
 * period drops execution ownership so remote readers can finish. */
void synchronize_rcu(void)
{
    u64 seq[SMP_MAX_CPUS];
    struct kernel_execution_suspend_token token = {0};
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (unsigned int i = 0; i < SMP_MAX_CPUS; ++i)
        seq[i] = __atomic_load_n(&readers[i].seq, __ATOMIC_ACQUIRE);
    for (unsigned int i = 0; i < SMP_MAX_CPUS; ++i) {
        if (!(seq[i] & 1)) continue;
        if (!token.active && kernel_execution_is_outermost())
            kernel_execution_suspend_irqrestore(&token);
        while (seq[i] == __atomic_load_n(&readers[i].seq, __ATOMIC_ACQUIRE)) {
            smp_membarrier_poll();
            __asm__ volatile("pause" : : : "memory");
        }
    }
    if (token.active) kernel_execution_resume_irqsave(&token);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
EXPORT_SYMBOL(synchronize_rcu);

static DEFINE_SPINLOCK(callback_lock);
static struct rcu_head *pending;
static struct rcu_head **tail = &pending;

static void rcu_process_callbacks(struct work_struct *work)
{
    (void)work;
    unsigned long flags;
    spin_lock_irqsave(&callback_lock, flags);
    struct rcu_head *list = pending;
    pending = NULL;
    tail = &pending;
    spin_unlock_irqrestore(&callback_lock, flags);
    if (!list) return;
    synchronize_rcu();
    while (list) {
        struct rcu_head *head = list;
        list = head->next;
        uintptr_t offset = (uintptr_t)head->func;
        if (offset < 4096) kvfree((u8 *)head - offset);
        else head->func(head);
    }
}
static DECLARE_WORK(rcu_work, rcu_process_callbacks);

/** @brief Transfer an embedded callback to a FIFO grace-period batch.
 * IRQ safe. The caller keeps the containing object alive until invocation. */
void call_rcu(struct rcu_head *head, rcu_callback_t func)
{
    head->func = func;
    head->next = NULL;
    unsigned long flags;
    spin_lock_irqsave(&callback_lock, flags);
    bool first = !pending;
    *tail = head;
    tail = &head->next;
    if (first) schedule_work(&rcu_work);
    spin_unlock_irqrestore(&callback_lock, flags);
}
EXPORT_SYMBOL(call_rcu);

/** @brief Queue a free using the embedded member offset, without allocation.
 * The headless variant may wait for readers synchronously. */
void kvfree_call_rcu(struct rcu_head *head, void *ptr)
{
    if (!ptr) return;
    if (head) {
        call_rcu(head, (rcu_callback_t)((uintptr_t)head - (uintptr_t)ptr));
    } else {
        synchronize_rcu();
        kvfree(ptr);
    }
}
EXPORT_SYMBOL(kvfree_call_rcu);

/** @brief Drain all callback generations submitted before this barrier. */
void rcu_barrier(void)
{
    flush_work(&rcu_work);
}
EXPORT_SYMBOL(rcu_barrier);
