/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/mutex.h>
#include <linux/export.h>
#include <linux/errno.h>

int mutex_trylock(struct mutex *lock)
{
    bool expected = false;
    return __atomic_compare_exchange_n(&lock->locked, &expected, true, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
EXPORT_SYMBOL(mutex_trylock);

static int lock_interruptible(struct mutex *lock, int state)
{
    int rc = __relief_wait_forever(lock->wait, mutex_trylock(lock), state, 1);
    return rc == -ERESTARTSYS ? -EINTR : rc;
}

void mutex_lock(struct mutex *lock)
{
    if (lock_interruptible(lock, TASK_UNINTERRUPTIBLE)) __builtin_trap();
}
EXPORT_SYMBOL(mutex_lock);
int mutex_lock_interruptible(struct mutex *lock)
{
    return lock_interruptible(lock, TASK_INTERRUPTIBLE);
}
EXPORT_SYMBOL(mutex_lock_interruptible);
int mutex_lock_killable(struct mutex *lock)
{
    return lock_interruptible(lock, TASK_KILLABLE);
}
EXPORT_SYMBOL(mutex_lock_killable);

void mutex_unlock(struct mutex *lock)
{
    __atomic_store_n(&lock->locked, false, __ATOMIC_RELEASE);
    /* Pair with the condition check after enqueue. Only one waiter can win. */
    if (wq_has_sleeper(&lock->wait)) wake_up(&lock->wait);
}
EXPORT_SYMBOL(mutex_unlock);
