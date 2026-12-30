/* SPDX-License-Identifier: Apache-2.0 */
#include "futex.h"
#include <linux/sched/rt.h>
#include <linux/sched/signal.h>
#include <reliefnt/syscall_internal.h>

void futex_queue(struct futex_q *q, struct futex_hash_bucket *hb)
{
    int prio = q->task->normal_prio;
    plist_node_init(&q->list, prio < MAX_RT_PRIO ? prio : MAX_RT_PRIO);
    q->lock_ptr = &hb->lock;
    atomic_inc(&hb->waiters);
    plist_add(&q->list, &hb->chain);
}

/* lock_ptr is also a lifetime fence. Once NULL is visible to the waiter
 * the waker must no longer touch the node. */
void __futex_unqueue(struct futex_q *q)
{
    struct futex_hash_bucket *hb = container_of(q->lock_ptr, struct futex_hash_bucket, lock);
    plist_del(&q->list, &hb->chain);
    atomic_dec(&hb->waiters);
    if (q->pi_state) futex_unqueue_pi(q);
    __atomic_store_n(&q->lock_ptr, NULL, __ATOMIC_RELEASE);
}

static void futex_unqueue(struct futex_q *q)
{
    unsigned long flags;
    for (;;) {
        spinlock_t *lock = __atomic_load_n(&q->lock_ptr, __ATOMIC_ACQUIRE);
        if (!lock) return;
        spin_lock_irqsave(lock, flags);
        if (q->lock_ptr == lock) {
            __futex_unqueue(q);
            spin_unlock_irqrestore(lock, flags);
            return;
        }
        spin_unlock_irqrestore(lock, flags);
    }
}

static int finish_waiters(struct task_struct *task)
{
    struct futex_q *queues = task->futex_q;
    for (unsigned int i = 0; i < task->futex_waitv_count; ++i)
        futex_unqueue(&queues[i]);
    if (queues) {
        kfree(queues->rt_waiter);
        kfree(queues->requeue_pi_key);
        kfree(queues);
    }
    int result = __atomic_load_n(&task->futex_result, __ATOMIC_ACQUIRE);
    task->futex_q = NULL;
    task->futex_pi = false;
    task->futex_waitv_count = 0;
    task->futex_timeout = (struct task_futex_timeout){0};
    return result;
}

void futex_cancel_wait(struct task_struct *task)
{
    if (!task->futex_q) return;
    finish_waiters(task);
}

bool futex_wake_mark(struct futex_q *q, int result)
{
    struct task_struct *task = q->task;
    int waiting = -EINPROGRESS;
    if (!__atomic_compare_exchange_n(&task->futex_result, &waiting, result, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return false;
    sched_mark_ready(task->pid);
    __futex_unqueue(q);
    return true;
}

int futex_wake_locked(struct futex_hash_bucket *hb, const union futex_key *key, int nr, u32 bitset)
{
    struct futex_q *q, *next;
    int count = 0;
    if (!bitset) return -EINVAL;
    if (nr <= 0) return 0;
    plist_for_each_entry_safe(q, next, &hb->chain, list) {
        if (!futex_match(&q->key, key)) continue;
        if (q->pi_state || q->rt_waiter) return -EINVAL;
        if (!(q->bitset & bitset) || !futex_timeout_left(&q->task->futex_timeout)) continue;
        if (futex_wake_mark(q, q - q->task->futex_q) && ++count == nr) break;
    }
    return count;
}

int futex_wake_key(const union futex_key *key, int nr, u32 bitset)
{
    struct futex_hash_bucket *hb = futex_hash(key);
    unsigned long flags;
    spin_lock_irqsave(&hb->lock, flags);
    int ret = futex_wake_locked(hb, key, nr, bitset);
    spin_unlock_irqrestore(&hb->lock, flags);
    return ret;
}

/* A parked system call retains its own queues across scheduler re-entry.
 * Test the result again after marking the task blocked to close the wake race. */
int64_t futex_wait_resume(struct task_struct *task)
{
    if (__atomic_load_n(&task->futex_result, __ATOMIC_ACQUIRE) != -EINPROGRESS)
        return finish_waiters(task);
    u64 left = futex_timeout_left(&task->futex_timeout);
    if (!left || signal_pending(task)) {
        if (left && task->futex_pi) {
            sched_mark_ready(task->pid);
            return KERNEL_SYSCALL_BLOCKED;
        }
        int ret = finish_waiters(task);
        return ret != -EINPROGRESS ? ret : left ? -EINTR : -ETIMEDOUT;
    }
    futex_timeout_park(&task->futex_timeout, left);
    if (__atomic_load_n(&task->futex_result, __ATOMIC_ACQUIRE) != -EINPROGRESS)
        sched_mark_ready(task->pid);
    return KERNEL_SYSCALL_BLOCKED;
}

/** @brief Check a vector and publish all its waiters in a single transaction.
 * Repeated words or colliding keys need only one acquisition per bucket. */
int64_t futex_wait_multiple(struct task_struct *task, struct futex_q *queues,
                            struct futex_waitv *entries, unsigned int count,
                            const struct task_futex_timeout *timeout)
{
    struct futex_hash_bucket *buckets[FUTEX_WAITV_MAX];
    unsigned int used = 0;
    unsigned long flags;
    int64_t ret = -EAGAIN;
    for (unsigned int i = 0; i < count; ++i) {
        struct futex_hash_bucket *hb = futex_hash(&queues[i].key);
        unsigned int j = 0;
        while (j < used && buckets[j] < hb) ++j;
        if (j < used && buckets[j] == hb) continue;
        for (unsigned int k = used; k > j; --k) buckets[k] = buckets[k - 1];
        buckets[j] = hb;
        ++used;
    }
    local_irq_save(flags);
    for (unsigned int i = 0; i < used; ++i) spin_lock(&buckets[i]->lock);
    for (unsigned int i = 0; i < count; ++i) {
        if (futex_queue_conflicts_locked(futex_hash(&queues[i].key), &queues[i].key, false)) {
            ret = -EINVAL;
            goto out;
        }
        if (__atomic_load_n((u32 *)(uintptr_t)entries[i].uaddr, __ATOMIC_SEQ_CST) != entries[i].val)
            goto out;
    }
    u64 left = futex_timeout_left(timeout);
    if (!left) {
        ret = -ETIMEDOUT;
        goto out;
    }
    task->futex_q = queues;
    task->futex_waitv_count = count;
    task->futex_result = -EINPROGRESS;
    task->futex_timeout = *timeout;
    task->futex_pi = false;
    for (unsigned int i = 0; i < count; ++i) {
        queues[i].task = task;
        futex_queue(&queues[i], futex_hash(&queues[i].key));
    }
    futex_timeout_park(timeout, left);
    ret = KERNEL_SYSCALL_BLOCKED;
out:
    while (used) spin_unlock(&buckets[--used]->lock);
    local_irq_restore(flags);
    return ret;
}
