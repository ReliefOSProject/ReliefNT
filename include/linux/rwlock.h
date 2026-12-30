/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_RWLOCK_H
#define _LINUX_RWLOCK_H
#include <linux/atomic.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>
#include <linux/spinlock.h>

typedef struct qrwlock {
    union {
        atomic_t cnts;
        struct { u8 wlocked, __lstate[3]; };
    };
    arch_spinlock_t wait_lock;
} arch_rwlock_t;
typedef struct { arch_rwlock_t raw_lock; } rwlock_t;
#define __RW_LOCK_UNLOCKED(name) { .raw_lock = { .cnts = ATOMIC_INIT(0), \
    .wait_lock = __ARCH_SPIN_LOCK_UNLOCKED } }
#define DEFINE_RWLOCK(name) rwlock_t name = __RW_LOCK_UNLOCKED(name)
#define rwlock_init(lock) do { *(lock) = (rwlock_t)__RW_LOCK_UNLOCKED(lock); } while (0)
#define _QW_LOCKED 0xff
#define _QW_WAITING 0x100
#define _QW_WMASK 0x1ff
#define _QR_BIAS 0x200

void queued_read_lock_slowpath(struct qrwlock *lock);
void queued_write_lock_slowpath(struct qrwlock *lock);

/** @brief Pin this CPU until read_unlock. Concurrent readers share the high bits. */
static inline void read_lock(rwlock_t *lock)
{
    preempt_disable();
    if (atomic_add_return(_QR_BIAS, &lock->raw_lock.cnts) & _QW_WMASK)
        queued_read_lock_slowpath(&lock->raw_lock);
}
static inline void read_unlock(rwlock_t *lock)
{
    atomic_sub(_QR_BIAS, &lock->raw_lock.cnts);
    preempt_enable();
}
static inline int read_trylock(rwlock_t *lock)
{
    preempt_disable();
    if (!(atomic_add_return(_QR_BIAS, &lock->raw_lock.cnts) & _QW_WMASK)) return 1;
    read_unlock(lock);
    return 0;
}
static inline void write_lock(rwlock_t *lock)
{
    preempt_disable();
    if (atomic_cmpxchg(&lock->raw_lock.cnts, 0, _QW_LOCKED))
        queued_write_lock_slowpath(&lock->raw_lock);
}
static inline int write_trylock(rwlock_t *lock)
{
    preempt_disable();
    if (!atomic_cmpxchg(&lock->raw_lock.cnts, 0, _QW_LOCKED)) return 1;
    preempt_enable();
    return 0;
}
static inline void write_unlock(rwlock_t *lock)
{
    __atomic_store_n(&lock->raw_lock.wlocked, 0, __ATOMIC_RELEASE);
    preempt_enable();
}
#define read_lock_irqsave(l, f) do { local_irq_save(f); read_lock(l); } while (0)
#define read_unlock_irqrestore(l, f) do { read_unlock(l); local_irq_restore(f); } while (0)
#define write_lock_irqsave(l, f) do { local_irq_save(f); write_lock(l); } while (0)
#define write_unlock_irqrestore(l, f) do { write_unlock(l); local_irq_restore(f); } while (0)
#define read_lock_irq(l) do { local_irq_disable(); read_lock(l); } while (0)
#define read_unlock_irq(l) do { read_unlock(l); local_irq_enable(); } while (0)
#define write_lock_irq(l) do { local_irq_disable(); write_lock(l); } while (0)
#define write_unlock_irq(l) do { write_unlock(l); local_irq_enable(); } while (0)
#endif
