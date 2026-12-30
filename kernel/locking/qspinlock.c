/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/qspinlock.h>
#include <asm/processor.h>
#include <linux/export.h>
#include <linux/smp.h>

/* One waiting node for each interrupted execution level. The tail identifies
 * the CPU plus one (zero is empty) and an index into that CPU's nodes. */
struct mcs_spinlock {
    struct mcs_spinlock *next;
    unsigned int locked;
};
struct qnodes {
    struct mcs_spinlock nodes[1 << _Q_TAIL_IDX_BITS];
    unsigned int depth;
} __attribute__((aligned(64)));
static struct qnodes qnodes[NR_CPUS];

static inline void spin_wait(void)
{
    smp_membarrier_poll();
    cpu_relax();
}

/** @brief Queue contenders behind a single successor, with a pending-bit fast handoff.
 *
 * Callers have pinned their CPU. Only the first waiter spins on the global
 * word, successors wait for their predecessor to grant the head position.
 */
void queued_spin_lock_slowpath(struct qspinlock *lock, u32 val)
{
    if (val == _Q_LOCKED_VAL) {
        int expected = _Q_LOCKED_VAL;
        if (__atomic_compare_exchange_n(&lock->val.counter, &expected, _Q_LOCKED_VAL | _Q_PENDING_VAL,
                                         false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            while (__atomic_load_n(&lock->locked, __ATOMIC_ACQUIRE)) spin_wait();
            __atomic_store_n(&lock->locked_pending, _Q_LOCKED_VAL, __ATOMIC_RELAXED);
            return;
        }
    }
    unsigned int cpu = smp_current_cpu();
    struct qnodes *local = &qnodes[cpu];
    unsigned int index = __atomic_fetch_add(&local->depth, 1, __ATOMIC_RELAXED);
    if (index >= (1U << _Q_TAIL_IDX_BITS)) {
        while (!queued_spin_trylock(lock)) spin_wait();
        goto done;
    }
    struct mcs_spinlock *node = &local->nodes[index];
    node->next = NULL;
    node->locked = 0;
    if (queued_spin_trylock(lock)) goto done;
    u16 tail = ((cpu + 1) << _Q_TAIL_IDX_BITS) | index;
    u16 old = __atomic_exchange_n(&lock->tail, tail, __ATOMIC_ACQ_REL);
    if (old) {
        unsigned int prev_cpu = (old >> _Q_TAIL_IDX_BITS) - 1;
        struct mcs_spinlock *prev = &qnodes[prev_cpu].nodes[old & ((1U << _Q_TAIL_IDX_BITS) - 1)];
        __atomic_store_n(&prev->next, node, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&node->locked, __ATOMIC_ACQUIRE)) spin_wait();
    }
    while (__atomic_load_n(&lock->locked_pending, __ATOMIC_ACQUIRE)) spin_wait();
    /* No successor can arrive between clearing our tail and taking ownership. */
    int expected = (u32)tail << _Q_TAIL_OFFSET;
    if (__atomic_compare_exchange_n(&lock->val.counter, &expected, _Q_LOCKED_VAL, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) goto done;
    __atomic_store_n(&lock->locked, _Q_LOCKED_VAL, __ATOMIC_RELAXED);
    struct mcs_spinlock *next;
    while (!(next = __atomic_load_n(&node->next, __ATOMIC_ACQUIRE))) spin_wait();
    __atomic_store_n(&next->locked, 1, __ATOMIC_RELEASE);
done:
    __atomic_fetch_sub(&local->depth, 1, __ATOMIC_RELAXED);
}
EXPORT_SYMBOL(queued_spin_lock_slowpath);
