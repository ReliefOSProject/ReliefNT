/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __KERNEL_RTMUTEX_COMMON_H
#define __KERNEL_RTMUTEX_COMMON_H
#include <linux/rtmutex.h>
#include <linux/rbtree.h>
#include <linux/sched.h>

struct rt_waiter_node {
    struct rb_node entry;
    int prio;
    u64 deadline;
};

struct rt_mutex_waiter {
    struct rt_waiter_node tree;
    struct rt_waiter_node pi_tree;
    struct task_struct *task;
    struct rt_mutex_base *lock;
    unsigned int wake_state;
    struct ww_acquire_ctx *ww_ctx;
};

static inline struct rt_mutex_waiter *rt_mutex_top_waiter(struct rt_mutex_base *lock)
{
    return rb_entry_safe(rb_first_cached(&lock->waiters), struct rt_mutex_waiter, tree.entry);
}

static inline struct task_struct *rt_mutex_owner(struct rt_mutex_base *lock)
{
    return READ_ONCE(lock->owner);
}

void rt_mutex_init_proxy_locked(struct rt_mutex_base *lock, struct task_struct *owner);
void rt_mutex_proxy_unlock(struct rt_mutex_base *lock);
int rt_mutex_start_proxy_lock(struct rt_mutex_base *lock, struct rt_mutex_waiter *waiter,
                              struct task_struct *task);
bool rt_mutex_cleanup_proxy_lock(struct rt_mutex_base *lock, struct rt_mutex_waiter *waiter);
void rt_mutex_futex_unlock(struct rt_mutex_base *lock);
struct rt_mutex_waiter *__rt_mutex_futex_unlock(struct rt_mutex_base *lock);
#endif
