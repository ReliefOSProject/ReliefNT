/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_MUTEX_H
#define RELIEFNT_LINUX_MUTEX_H
#include <linux/wait.h>

struct mutex {
    bool locked;
    wait_queue_head_t wait;
};
#define __MUTEX_INITIALIZER(name) { .wait = __WAIT_QUEUE_HEAD_INITIALIZER((name).wait) }
#define DEFINE_MUTEX(name) struct mutex name = __MUTEX_INITIALIZER(name)
static inline void mutex_init(struct mutex *lock)
{
    lock->locked = false;
    init_waitqueue_head(&lock->wait);
}
static inline void mutex_destroy(struct mutex *lock) { (void)lock; }
static inline bool mutex_is_locked(struct mutex *lock)
{
    return __atomic_load_n(&lock->locked, __ATOMIC_RELAXED);
}
int mutex_trylock(struct mutex *lock);
void mutex_lock(struct mutex *lock);
int mutex_lock_interruptible(struct mutex *lock);
int mutex_lock_killable(struct mutex *lock);
void mutex_unlock(struct mutex *lock);
#endif
