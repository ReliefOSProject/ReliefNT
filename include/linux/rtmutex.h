/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_RT_MUTEX_H
#define __LINUX_RT_MUTEX_H
#include <linux/compiler.h>
#include <linux/rbtree_types.h>
#include <linux/spinlock_types_raw.h>

struct task_struct;
struct lock_class_key;
struct rt_mutex_waiter;
extern int max_lock_depth;

/** @brief Priority-inheriting ownership and priority-ordered waiters. */
struct rt_mutex_base {
    raw_spinlock_t wait_lock;
    struct rb_root_cached waiters;
    struct task_struct *owner;
};
struct rt_mutex { struct rt_mutex_base rtmutex; };

#define __RT_MUTEX_BASE_INITIALIZER(name) { \
    .wait_lock = __RAW_SPIN_LOCK_UNLOCKED((name).wait_lock), \
    .waiters = RB_ROOT_CACHED, .owner = NULL }
#define __RT_MUTEX_INITIALIZER(name) { .rtmutex = __RT_MUTEX_BASE_INITIALIZER((name).rtmutex) }
#define DEFINE_RT_MUTEX(name) struct rt_mutex name = __RT_MUTEX_INITIALIZER(name)
static inline bool rt_mutex_base_is_locked(struct rt_mutex_base *lock)
{
    return READ_ONCE(lock->owner) != NULL;
}
void rt_mutex_base_init(struct rt_mutex_base *lock);
void __rt_mutex_init(struct rt_mutex *lock, const char *name, struct lock_class_key *key);
#define rt_mutex_init(lock) __rt_mutex_init((lock), #lock, NULL)
void rt_mutex_lock(struct rt_mutex *lock);
#define rt_mutex_lock_nested(lock, subclass) rt_mutex_lock(lock)
#define rt_mutex_lock_nest_lock(lock, nest) rt_mutex_lock(lock)
int rt_mutex_lock_interruptible(struct rt_mutex *lock);
int rt_mutex_lock_killable(struct rt_mutex *lock);
int rt_mutex_trylock(struct rt_mutex *lock);
void rt_mutex_unlock(struct rt_mutex *lock);
#endif
