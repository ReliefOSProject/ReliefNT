/* SPDX-License-Identifier: Apache-2.0 */
#include "rtmutex_common.h"
#include "../sched/internal.h"
#include <linux/completion.h>
#include <linux/export.h>
#include <linux/errno.h>
#include <asm/current.h>

int max_lock_depth = 1024;

struct rt_mutex_sleeper {
    struct rt_mutex_waiter waiter;
    struct completion done;
};

/* The run queue lock serializes chain changes with priority changes, including
 * proxy waiters. A lock contributes only its leftmost waiter to the owner's
 * PI tree. Non-RT waiters of the same class retain arrival order. */
static int waiter_prio(const struct task_struct *task)
{
    return rt_task(task) ? task->prio : DEFAULT_PRIO;
}

static void enqueue_node(struct rb_root_cached *root, struct rt_waiter_node *node)
{
    struct rb_node **link = &root->rb_root.rb_node;
    struct rb_node *parent = NULL;
    bool first = true;
    while (*link) {
        parent = *link;
        struct rt_waiter_node *pos = rb_entry(parent, struct rt_waiter_node, entry);
        if (node->prio < pos->prio) {
            link = &parent->rb_left;
        } else {
            link = &parent->rb_right;
            first = false;
        }
    }
    rb_link_node(&node->entry, parent, link);
    rb_insert_color_cached(&node->entry, root, first);
}

static void pi_replace(struct task_struct *owner, struct rt_mutex_waiter *prev,
                       struct rt_mutex_waiter *next)
{
    if (!owner || (prev == next && (!next || next->tree.prio == next->pi_tree.prio))) return;
    raw_spin_lock(&owner->pi_lock);
    if (prev) {
        rb_erase_cached(&prev->pi_tree.entry, &owner->pi_waiters);
        RB_CLEAR_NODE(&prev->pi_tree.entry);
    }
    if (next) {
        next->pi_tree.prio = next->tree.prio;
        enqueue_node(&owner->pi_waiters, &next->pi_tree);
    }
    raw_spin_unlock(&owner->pi_lock);
}

static void set_blocked_on(struct task_struct *task, struct rt_mutex_waiter *waiter)
{
    raw_spin_lock(&task->pi_lock);
    task->pi_blocked_on = waiter;
    raw_spin_unlock(&task->pi_lock);
}

/** @brief Propagate both inheritance and deboost through nested waits. */
void rt_mutex_adjust_pi_locked(struct task_struct *task)
{
    while (task) {
        raw_spin_lock(&task->pi_lock);
        struct rt_mutex_waiter *top = rb_entry_safe(rb_first_cached(&task->pi_waiters),
                                                    struct rt_mutex_waiter, pi_tree.entry);
        int oldprio = task->prio;
        rt_mutex_setprio(task, top ? top->task : NULL);
        struct rt_mutex_waiter *waiter = task->pi_blocked_on;
        raw_spin_unlock(&task->pi_lock);
        if (!waiter || oldprio == task->prio) break;
        struct rt_mutex_base *lock = waiter->lock;
        raw_spin_lock(&lock->wait_lock);
        struct rt_mutex_waiter *prev = rt_mutex_top_waiter(lock);
        if (waiter->tree.prio != waiter_prio(task)) {
            rb_erase_cached(&waiter->tree.entry, &lock->waiters);
            waiter->tree.prio = waiter_prio(task);
            enqueue_node(&lock->waiters, &waiter->tree);
        }
        struct rt_mutex_waiter *next = rt_mutex_top_waiter(lock);
        task = lock->owner;
        pi_replace(task, prev, next);
        raw_spin_unlock(&lock->wait_lock);
        if (next != waiter && prev == next) break;
    }
}

void rt_mutex_base_init(struct rt_mutex_base *lock)
{
    raw_spin_lock_init(&lock->wait_lock);
    lock->waiters = RB_ROOT_CACHED;
    lock->owner = NULL;
}

void __rt_mutex_init(struct rt_mutex *lock, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    rt_mutex_base_init(&lock->rtmutex);
}
EXPORT_SYMBOL_GPL(__rt_mutex_init);

void rt_mutex_init_proxy_locked(struct rt_mutex_base *lock, struct task_struct *owner)
{
    rt_mutex_base_init(lock);
    lock->owner = owner;
}

void rt_mutex_proxy_unlock(struct rt_mutex_base *lock)
{
    WRITE_ONCE(lock->owner, NULL);
}

static int task_blocks_on_rt_mutex(struct rt_mutex_base *lock, struct rt_mutex_waiter *waiter,
                                   struct task_struct *task)
{
    int depth = 0;
    if (task->pi_blocked_on) return -EDEADLK;
    for (struct task_struct *p = lock->owner; p; ) {
        if (p == task || ++depth > max_lock_depth) return -EDEADLK;
        if (!p->pi_blocked_on) break;
        p = p->pi_blocked_on->lock->owner;
    }
    *waiter = (struct rt_mutex_waiter){
        .lock = lock, .task = task, .wake_state = TASK_NORMAL,
        .tree.prio = waiter_prio(task),
    };
    RB_CLEAR_NODE(&waiter->pi_tree.entry);
    struct rt_mutex_waiter *prev = rt_mutex_top_waiter(lock);
    enqueue_node(&lock->waiters, &waiter->tree);
    set_blocked_on(task, waiter);
    pi_replace(lock->owner, prev, rt_mutex_top_waiter(lock));
    return 0;
}

int rt_mutex_start_proxy_lock(struct rt_mutex_base *lock, struct rt_mutex_waiter *waiter,
                              struct task_struct *task)
{
    unsigned long flags;
    int ret = 1;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    raw_spin_lock(&lock->wait_lock);
    if (!lock->owner) WRITE_ONCE(lock->owner, task);
    else ret = task_blocks_on_rt_mutex(lock, waiter, task);
    raw_spin_unlock(&lock->wait_lock);
    if (!ret) rt_mutex_adjust_pi_locked(lock->owner);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return ret;
}

bool rt_mutex_cleanup_proxy_lock(struct rt_mutex_base *lock, struct rt_mutex_waiter *waiter)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    raw_spin_lock(&lock->wait_lock);
    bool removed = waiter->task->pi_blocked_on == waiter;
    if (removed) {
        struct rt_mutex_waiter *prev = rt_mutex_top_waiter(lock);
        rb_erase_cached(&waiter->tree.entry, &lock->waiters);
        RB_CLEAR_NODE(&waiter->tree.entry);
        set_blocked_on(waiter->task, NULL);
        pi_replace(lock->owner, prev, rt_mutex_top_waiter(lock));
    }
    raw_spin_unlock(&lock->wait_lock);
    if (removed) rt_mutex_adjust_pi_locked(lock->owner);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return removed;
}

/* The caller holds scheduler_lock. Publish ownership before waking the
 * selected waiter, so cancellation can distinguish handoff from removal. */
struct rt_mutex_waiter *__rt_mutex_futex_unlock(struct rt_mutex_base *lock)
{
    raw_spin_lock(&lock->wait_lock);
    struct task_struct *owner = lock->owner;
    struct rt_mutex_waiter *waiter = rt_mutex_top_waiter(lock);
    if (waiter) {
        pi_replace(owner, waiter, NULL);
        rb_erase_cached(&waiter->tree.entry, &lock->waiters);
        RB_CLEAR_NODE(&waiter->tree.entry);
        set_blocked_on(waiter->task, NULL);
        WRITE_ONCE(lock->owner, waiter->task);
        pi_replace(waiter->task, NULL, rt_mutex_top_waiter(lock));
    } else {
        WRITE_ONCE(lock->owner, NULL);
    }
    raw_spin_unlock(&lock->wait_lock);
    if (waiter) {
        rt_mutex_adjust_pi_locked(owner);
        rt_mutex_adjust_pi_locked(waiter->task);
    }
    return waiter;
}

void rt_mutex_futex_unlock(struct rt_mutex_base *lock)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    __rt_mutex_futex_unlock(lock);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

static int __rt_mutex_lock(struct rt_mutex_base *lock, unsigned int state)
{
    struct rt_mutex_sleeper sleeper;
    init_completion(&sleeper.done);
    int ret = rt_mutex_start_proxy_lock(lock, &sleeper.waiter, current);
    if (ret) return ret > 0 ? 0 : ret;
    ret = wait_for_completion_state(&sleeper.done, state);
    if (!ret) return 0;
    if (rt_mutex_cleanup_proxy_lock(lock, &sleeper.waiter))
        return ret == -ERESTARTSYS ? -EINTR : ret;
    /* A grant won the race. Keep stack storage alive until complete(). */
    wait_for_completion(&sleeper.done);
    return 0;
}

void rt_mutex_lock(struct rt_mutex *lock)
{
    if (__rt_mutex_lock(&lock->rtmutex, TASK_UNINTERRUPTIBLE)) __builtin_trap();
}
EXPORT_SYMBOL_GPL(rt_mutex_lock);

int rt_mutex_lock_interruptible(struct rt_mutex *lock)
{
    return __rt_mutex_lock(&lock->rtmutex, TASK_INTERRUPTIBLE);
}
EXPORT_SYMBOL_GPL(rt_mutex_lock_interruptible);

int rt_mutex_lock_killable(struct rt_mutex *lock)
{
    return __rt_mutex_lock(&lock->rtmutex, TASK_KILLABLE);
}
EXPORT_SYMBOL_GPL(rt_mutex_lock_killable);

int rt_mutex_trylock(struct rt_mutex *lock)
{
    unsigned long flags;
    struct rt_mutex_base *base = &lock->rtmutex;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    raw_spin_lock(&base->wait_lock);
    int acquired = !base->owner;
    if (acquired) WRITE_ONCE(base->owner, current);
    raw_spin_unlock(&base->wait_lock);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return acquired;
}
EXPORT_SYMBOL_GPL(rt_mutex_trylock);

void rt_mutex_unlock(struct rt_mutex *lock)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct rt_mutex_waiter *next = __rt_mutex_futex_unlock(&lock->rtmutex);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (next) complete(&container_of(next, struct rt_mutex_sleeper, waiter)->done);
}
EXPORT_SYMBOL_GPL(rt_mutex_unlock);
