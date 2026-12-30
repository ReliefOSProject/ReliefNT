/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/semaphore.h>
#include <linux/completion.h>
#include <linux/sched.h>
#include <linux/errno.h>
#include <linux/export.h>

struct semaphore_waiter {
    struct list_head list;
    struct task_struct *task;
    bool up;
    struct completion ready;
};

/** @brief Reserve one permit or enqueue in FIFO order. A concurrent up()
 * hands the token directly to the selected waiter, even during timeout. */
static int __down_common(struct semaphore *sem, unsigned int state, long timeout)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&sem->lock, flags);
    if (sem->count) {
        --sem->count;
        raw_spin_unlock_irqrestore(&sem->lock, flags);
        return 0;
    }
    if (timeout <= 0) {
        raw_spin_unlock_irqrestore(&sem->lock, flags);
        return -ETIME;
    }
    struct semaphore_waiter waiter = { .task = sched_current_task() };
    init_completion(&waiter.ready);
    list_add_tail(&waiter.list, &sem->wait_list);
    raw_spin_unlock_irqrestore(&sem->lock, flags);

    long rc;
    if (state == TASK_INTERRUPTIBLE) rc = wait_for_completion_interruptible_timeout(&waiter.ready, timeout);
    else if (state == TASK_KILLABLE) rc = wait_for_completion_killable_timeout(&waiter.ready, timeout);
    else rc = wait_for_completion_timeout(&waiter.ready, timeout);

    raw_spin_lock_irqsave(&sem->lock, flags);
    int ret = 0;
    if (!waiter.up) {
        list_del(&waiter.list);
        ret = rc < 0 ? -EINTR : -ETIME;
    }
    raw_spin_unlock_irqrestore(&sem->lock, flags);
    return ret;
}

void down(struct semaphore *sem)
{
    while (__down_common(sem, TASK_UNINTERRUPTIBLE, MAX_SCHEDULE_TIMEOUT)) {}
}
EXPORT_SYMBOL(down);

int down_interruptible(struct semaphore *sem)
{
    return __down_common(sem, TASK_INTERRUPTIBLE, MAX_SCHEDULE_TIMEOUT);
}
EXPORT_SYMBOL(down_interruptible);

int down_killable(struct semaphore *sem)
{
    return __down_common(sem, TASK_KILLABLE, MAX_SCHEDULE_TIMEOUT);
}
EXPORT_SYMBOL(down_killable);

int down_timeout(struct semaphore *sem, long timeout)
{
    return __down_common(sem, TASK_UNINTERRUPTIBLE, timeout);
}
EXPORT_SYMBOL(down_timeout);

int down_trylock(struct semaphore *sem)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&sem->lock, flags);
    int failed = !sem->count;
    if (!failed) --sem->count;
    raw_spin_unlock_irqrestore(&sem->lock, flags);
    return failed;
}
EXPORT_SYMBOL(down_trylock);

void up(struct semaphore *sem)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&sem->lock, flags);
    if (list_empty(&sem->wait_list)) ++sem->count;
    else {
        struct semaphore_waiter *waiter = list_first_entry(&sem->wait_list, struct semaphore_waiter, list);
        list_del(&waiter->list);
        waiter->up = true;
        complete(&waiter->ready);
    }
    raw_spin_unlock_irqrestore(&sem->lock, flags);
}
EXPORT_SYMBOL(up);
