/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/rwlock.h>
#include <reliefnt/smp.h>

static inline void lock_wait(void)
{
    smp_membarrier_poll();
    __asm__ volatile("pause" ::: "memory");
}

/** @brief An interrupt reader can nest a running reader ahead of a queued writer. */
void queued_read_lock_slowpath(struct qrwlock *lock)
{
    bool queue = !irqs_disabled();
    if (queue) {
        atomic_sub(_QR_BIAS, &lock->cnts);
        arch_spin_lock(&lock->wait_lock);
        atomic_add(_QR_BIAS, &lock->cnts);
    }
    while (atomic_read_acquire(&lock->cnts) & _QW_LOCKED) lock_wait();
    if (queue) arch_spin_unlock(&lock->wait_lock);
}
EXPORT_SYMBOL(queued_read_lock_slowpath);

void queued_write_lock_slowpath(struct qrwlock *lock)
{
    arch_spin_lock(&lock->wait_lock);
    if (atomic_cmpxchg(&lock->cnts, 0, _QW_LOCKED)) {
        atomic_add(_QW_WAITING, &lock->cnts);
        while (atomic_read(&lock->cnts) != _QW_WAITING ||
               atomic_cmpxchg(&lock->cnts, _QW_WAITING, _QW_LOCKED) != _QW_WAITING)
            lock_wait();
    }
    arch_spin_unlock(&lock->wait_lock);
}
EXPORT_SYMBOL(queued_write_lock_slowpath);
