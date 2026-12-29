/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SPINLOCK_H
#define RELIEFNT_LINUX_SPINLOCK_H
#include <reliefnt/lock.h>

typedef struct kernel_spinlock spinlock_t;
#define __SPIN_LOCK_UNLOCKED(name) KERNEL_SPINLOCK_INIT
#define DEFINE_SPINLOCK(name) spinlock_t name = __SPIN_LOCK_UNLOCKED(name)
static inline void spin_lock_init(spinlock_t *lock) { kernel_spin_init(lock); }
static inline void spin_lock(spinlock_t *lock) { kernel_spin_lock(lock); }
static inline void spin_unlock(spinlock_t *lock) { kernel_spin_unlock(lock); }
#define spin_lock_irqsave(lock, flags) kernel_spin_lock_irqsave((lock), &(flags))
#define spin_unlock_irqrestore(lock, flags) kernel_spin_unlock_irqrestore((lock), (flags))
#endif
