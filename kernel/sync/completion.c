/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/sched/signal.h>
#include <reliefnt/completion.h>
#include <reliefnt/kthread.h>
#include <reliefnt/smp.h>

/* Stack entries are linked only while the waiter retains its continuation.
 * The completion lock covers dequeue and wake, including timeout races. */
struct completion_waiter {
    struct list_head node;
    struct kthread *thread;
};

/** @brief Publish a credit or latch the event for every current and future wait. */
static void publish_completion(struct completion *x, bool all)
{
    unsigned long flags;
    spin_lock_irqsave(&x->wait.lock, flags);
    if (all) x->done = ~0U;
    else if (x->done != ~0U) ++x->done;
    while (!list_empty(&x->wait.task_list)) {
        struct completion_waiter *w = list_first_entry(&x->wait.task_list,
                                                        struct completion_waiter, node);
        list_del_init(&w->node);
        if (kthread_wake(w->thread) && !all) break;
    }
    spin_unlock_irqrestore(&x->wait.lock, flags);
}

void complete(struct completion *x) { publish_completion(x, false); }
EXPORT_SYMBOL(complete);
void complete_all(struct completion *x) { publish_completion(x, true); }
EXPORT_SYMBOL(complete_all);

/** @brief Observe producer writes under the same lock used for final publication. */
bool completion_done(struct completion *x)
{
    unsigned long flags;
    spin_lock_irqsave(&x->wait.lock, flags);
    bool ready = x->done != 0;
    spin_unlock_irqrestore(&x->wait.lock, flags);
    return ready;
}
EXPORT_SYMBOL(completion_done);

/** @brief Consume one credit unless complete_all latched the event. Lock held. */
static bool consume_completion(struct completion *x)
{
    if (!x->done) return false;
    if (x->done != ~0U) --x->done;
    return true;
}

bool try_wait_for_completion(struct completion *x)
{
    unsigned long flags;
    spin_lock_irqsave(&x->wait.lock, flags);
    bool ready = consume_completion(x);
    spin_unlock_irqrestore(&x->wait.lock, flags);
    return ready;
}
EXPORT_SYMBOL(try_wait_for_completion);

/** @brief A ready completion wins a simultaneous signal or timeout. */
static long wait_state(struct completion *x, unsigned long timeout, unsigned int state)
{
    if (timeout > __LONG_MAX__) timeout = __LONG_MAX__;
    if (try_wait_for_completion(x)) return timeout ? (long)timeout : 1;
    if (!timeout) return 0;
    unsigned long start = jiffies, flags;
    bool infinite = timeout == __LONG_MAX__;
    bool interruptible = state & (TASK_INTERRUPTIBLE | TASK_WAKEKILL);
    struct task_struct *task = interruptible ? sched_current_task() : NULL;
    struct completion_waiter waiter = { .thread = kthread_current() };
    INIT_LIST_HEAD(&waiter.node);
    struct kernel_execution_suspend_token token = {0};
    bool outer = kernel_execution_is_outermost();
    long rc = outer ? kernel_execution_suspend_irqrestore(&token) : 0;
    if (rc) return rc;

    spin_lock_irqsave(&x->wait.lock, flags);
    for (;;) {
        unsigned long elapsed = infinite ? 0 : jiffies - start;
        if (consume_completion(x)) {
            rc = elapsed < timeout ? (long)(timeout - elapsed) : 1;
            break;
        }
        if (rc < 0 || elapsed >= timeout) break;
        if (signal_pending_state(state, task)) {
            rc = -ERESTARTSYS;
            break;
        }
        if (waiter.thread && list_empty(&waiter.node))
            list_add_tail(&waiter.node, &x->wait.task_list);
        spin_unlock_irqrestore(&x->wait.lock, flags);
        /* kthread_wake records a pending wake even before the stack parks.
         * Scheduler-stack callers must keep dispatching local work instead. */
        if (!waiter.thread) rc = kthread_wait_tick();
        else if (kthread_should_stop()) rc = kthread_yield();
        else rc = kthread_sleep_until(interruptible ? jiffies + 1 :
                                      infinite ? UINT64_MAX : start + timeout);
        spin_lock_irqsave(&x->wait.lock, flags);
    }
    list_del_init(&waiter.node);
    spin_unlock_irqrestore(&x->wait.lock, flags);
    if (outer) {
        int resumed = kernel_execution_resume_irqsave(&token);
        if (resumed) return resumed;
    }
    return rc;
}

long kernel_wait_for_completion(struct completion *x, unsigned long timeout)
{
    return wait_state(x, timeout, TASK_UNINTERRUPTIBLE);
}

int wait_for_completion_state(struct completion *x, unsigned int state)
{
    long rc = wait_state(x, MAX_SCHEDULE_TIMEOUT, state);
    return rc < 0 ? (int)rc : 0;
}
EXPORT_SYMBOL(wait_for_completion_state);

int wait_for_completion_interruptible(struct completion *x)
{
    return wait_for_completion_state(x, TASK_INTERRUPTIBLE);
}
EXPORT_SYMBOL(wait_for_completion_interruptible);
int wait_for_completion_killable(struct completion *x)
{
    return wait_for_completion_state(x, TASK_KILLABLE);
}
EXPORT_SYMBOL(wait_for_completion_killable);
long wait_for_completion_interruptible_timeout(struct completion *x, unsigned long timeout)
{
    return wait_state(x, timeout, TASK_INTERRUPTIBLE);
}
EXPORT_SYMBOL(wait_for_completion_interruptible_timeout);
long wait_for_completion_killable_timeout(struct completion *x, unsigned long timeout)
{
    return wait_state(x, timeout, TASK_KILLABLE);
}
EXPORT_SYMBOL(wait_for_completion_killable_timeout);

/** @brief Wait in sleepable context. Returning before publication is unsafe. */
void wait_for_completion(struct completion *x)
{
    if (kernel_wait_for_completion(x, __LONG_MAX__) < 0) __builtin_trap();
}
EXPORT_SYMBOL(wait_for_completion);

unsigned long wait_for_completion_timeout(struct completion *x, unsigned long timeout)
{
    long remaining = kernel_wait_for_completion(x, timeout);
    return remaining > 0 ? (unsigned long)remaining : 0;
}
EXPORT_SYMBOL(wait_for_completion_timeout);
