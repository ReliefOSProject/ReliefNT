/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_QSPINLOCK_H
#define _ASM_X86_QSPINLOCK_H
#include <asm/spinlock_types.h>

void queued_spin_lock_slowpath(struct qspinlock *lock, u32 val);
static inline int queued_spin_is_locked(struct qspinlock *lock)
{
    return atomic_read(&lock->val);
}
static inline int queued_spin_is_contended(struct qspinlock *lock)
{
    return atomic_read(&lock->val) & ~_Q_LOCKED_MASK;
}
static inline int queued_spin_trylock(struct qspinlock *lock)
{
    int zero = 0;
    return __atomic_compare_exchange_n(&lock->val.counter, &zero, _Q_LOCKED_VAL, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline void queued_spin_lock(struct qspinlock *lock)
{
    int val = 0;
    if (!__atomic_compare_exchange_n(&lock->val.counter, &val, _Q_LOCKED_VAL, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        queued_spin_lock_slowpath(lock, val);
}
static inline void queued_spin_unlock(struct qspinlock *lock)
{
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}
#define arch_spin_lock queued_spin_lock
#define arch_spin_unlock queued_spin_unlock
#define arch_spin_trylock queued_spin_trylock
#define arch_spin_is_locked queued_spin_is_locked
#define arch_spin_is_contended queued_spin_is_contended
#endif
