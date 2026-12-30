/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_SPINLOCK_H
#define __LINUX_SPINLOCK_H

#include <linux/spinlock_types.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>
#include <linux/bottom_half.h>
#include <asm/spinlock.h>

/** @brief Initialize an unpublished raw lock. The caller owns its storage. */
static inline void raw_spin_lock_init(raw_spinlock_t *lock)
{
    *lock = (raw_spinlock_t)__RAW_SPIN_LOCK_UNLOCKED(lock);
}

/** @brief Pin the CPU and acquire the lock without changing interrupt state. */
static inline void raw_spin_lock(raw_spinlock_t *lock)
{
    preempt_disable();
    arch_spin_lock(&lock->raw_lock);
}

static inline int raw_spin_trylock(raw_spinlock_t *lock)
{
    preempt_disable();
    if (arch_spin_trylock(&lock->raw_lock)) return 1;
    preempt_enable();
    return 0;
}

static inline void raw_spin_unlock(raw_spinlock_t *lock)
{
    arch_spin_unlock(&lock->raw_lock);
    preempt_enable();
}

static inline void raw_spin_lock_irq(raw_spinlock_t *lock)
{
    local_irq_disable();
    raw_spin_lock(lock);
}

static inline void raw_spin_unlock_irq(raw_spinlock_t *lock)
{
    arch_spin_unlock(&lock->raw_lock);
    local_irq_enable();
    preempt_enable();
}

static inline void raw_spin_unlock_irqrestore(raw_spinlock_t *lock, unsigned long flags)
{
    arch_spin_unlock(&lock->raw_lock);
    local_irq_restore(flags);
    preempt_enable();
}

#define raw_spin_lock_irqsave(lock, flags) do { \
    local_irq_save(flags); \
    raw_spin_lock(lock); \
} while (0)

#define raw_spin_trylock_irqsave(lock, flags) ({ \
    int __got_lock; \
    local_irq_save(flags); \
    __got_lock = raw_spin_trylock(lock); \
    if (!__got_lock) local_irq_restore(flags); \
    __got_lock; \
})

#define raw_spin_is_locked(lock) arch_spin_is_locked(&(lock)->raw_lock)
#define raw_spin_is_contended(lock) arch_spin_is_contended(&(lock)->raw_lock)

static inline void spin_lock_init(spinlock_t *lock) { raw_spin_lock_init(&lock->rlock); }
static inline void spin_lock(spinlock_t *lock) { raw_spin_lock(&lock->rlock); }
static inline int spin_trylock(spinlock_t *lock) { return raw_spin_trylock(&lock->rlock); }
static inline void spin_unlock(spinlock_t *lock) { raw_spin_unlock(&lock->rlock); }
static inline void spin_lock_irq(spinlock_t *lock) { raw_spin_lock_irq(&lock->rlock); }
static inline void spin_unlock_irq(spinlock_t *lock) { raw_spin_unlock_irq(&lock->rlock); }
static inline void spin_unlock_irqrestore(spinlock_t *lock, unsigned long flags)
{
    raw_spin_unlock_irqrestore(&lock->rlock, flags);
}
#define spin_lock_irqsave(lock, flags) raw_spin_lock_irqsave(&(lock)->rlock, flags)
#define spin_trylock_irqsave(lock, flags) raw_spin_trylock_irqsave(&(lock)->rlock, flags)
#define spin_is_locked(lock) raw_spin_is_locked(&(lock)->rlock)
#define spin_is_contended(lock) raw_spin_is_contended(&(lock)->rlock)

static inline void raw_spin_lock_bh(raw_spinlock_t *lock)
{ local_bh_disable(); raw_spin_lock(lock); }
static inline void raw_spin_unlock_bh(raw_spinlock_t *lock)
{ raw_spin_unlock(lock); local_bh_enable(); }
static inline int raw_spin_trylock_bh(raw_spinlock_t *lock)
{
    local_bh_disable();
    if (raw_spin_trylock(lock)) return 1;
    local_bh_enable();
    return 0;
}
static inline void spin_lock_bh(spinlock_t *lock) { raw_spin_lock_bh(&lock->rlock); }
static inline void spin_unlock_bh(spinlock_t *lock) { raw_spin_unlock_bh(&lock->rlock); }
static inline int spin_trylock_bh(spinlock_t *lock) { return raw_spin_trylock_bh(&lock->rlock); }

#include <linux/rwlock.h>
#endif
