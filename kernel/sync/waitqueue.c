/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include <linux/wait.h>
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/errno.h>
#include <reliefnt/kthread.h>
#include <reliefnt/signal.h>
#include <reliefnt/smp.h>

int fatal_signal_pending(struct task_struct *task)
{
    return task && kernel_signal_fatal_pending(task);
}
EXPORT_SYMBOL(fatal_signal_pending);

void init_wait_entry(wait_queue_entry_t *entry, int flags)
{
    init_waitqueue_func_entry(entry, autoremove_wake_function);
    entry->flags = flags;
    entry->private = sched_current_task();
    entry->thread = kthread_current();
}
EXPORT_SYMBOL(init_wait_entry);

/* Priority entries precede ordinary waiters. Exclusive waits are FIFO. */
static void link_waiter(wait_queue_head_t *head, wait_queue_entry_t *entry)
{
    if (!list_empty(&entry->entry)) return;
    if ((entry->flags & WQ_FLAG_EXCLUSIVE) && !(entry->flags & WQ_FLAG_PRIORITY)) {
        list_add_tail(&entry->entry, &head->head);
        return;
    }
    struct list_head *at = &head->head;
    while (at->next != &head->head &&
           (list_entry(at->next, wait_queue_entry_t, entry)->flags & WQ_FLAG_PRIORITY))
        at = at->next;
    list_add(&entry->entry, at);
}

static void add_entry(wait_queue_head_t *head, wait_queue_entry_t *entry, unsigned int flags)
{
    unsigned long irq;
    spin_lock_irqsave(&head->lock, irq);
    entry->flags = (entry->flags & ~(WQ_FLAG_EXCLUSIVE | WQ_FLAG_PRIORITY)) | flags;
    entry->mode = TASK_NORMAL;
    entry->notified = false;
    if (entry->private == sched_current_task()) entry->thread = kthread_current();
    link_waiter(head, entry);
    spin_unlock_irqrestore(&head->lock, irq);
}

void add_wait_queue(wait_queue_head_t *head, wait_queue_entry_t *entry)
{
    add_entry(head, entry, 0);
}
EXPORT_SYMBOL(add_wait_queue);
void add_wait_queue_exclusive(wait_queue_head_t *head, wait_queue_entry_t *entry)
{
    add_entry(head, entry, WQ_FLAG_EXCLUSIVE);
}
EXPORT_SYMBOL(add_wait_queue_exclusive);
void add_wait_queue_priority(wait_queue_head_t *head, wait_queue_entry_t *entry)
{
    add_entry(head, entry, WQ_FLAG_EXCLUSIVE | WQ_FLAG_PRIORITY);
}
EXPORT_SYMBOL(add_wait_queue_priority);

void remove_wait_queue(wait_queue_head_t *head, wait_queue_entry_t *entry)
{
    unsigned long irq;
    spin_lock_irqsave(&head->lock, irq);
    list_del_init(&entry->entry);
    spin_unlock_irqrestore(&head->lock, irq);
}
EXPORT_SYMBOL(remove_wait_queue);

static long prepare(wait_queue_head_t *head, wait_queue_entry_t *entry,
                    unsigned int state, bool check_signal)
{
    struct task_struct *task = sched_current_task();
    bool interrupted = check_signal && signal_pending_state(state, task);
    unsigned long irq;
    spin_lock_irqsave(&head->lock, irq);
    if (interrupted) {
        list_del_init(&entry->entry);
    } else {
        entry->thread = kthread_current();
        entry->mode = state;
        __atomic_store_n(&entry->notified, false, __ATOMIC_RELEASE);
        link_waiter(head, entry);
    }
    spin_unlock_irqrestore(&head->lock, irq);
    return interrupted ? -ERESTARTSYS : 0;
}

void prepare_to_wait(wait_queue_head_t *head, wait_queue_entry_t *entry, int state)
{
    entry->flags &= ~WQ_FLAG_EXCLUSIVE;
    (void)prepare(head, entry, state, false);
}
EXPORT_SYMBOL(prepare_to_wait);
void prepare_to_wait_exclusive(wait_queue_head_t *head, wait_queue_entry_t *entry, int state)
{
    entry->flags |= WQ_FLAG_EXCLUSIVE;
    (void)prepare(head, entry, state, false);
}
EXPORT_SYMBOL(prepare_to_wait_exclusive);
long prepare_to_wait_event(wait_queue_head_t *head, wait_queue_entry_t *entry, int state)
{
    return prepare(head, entry, state, true);
}
EXPORT_SYMBOL(prepare_to_wait_event);
void finish_wait(wait_queue_head_t *head, wait_queue_entry_t *entry)
{
    remove_wait_queue(head, entry);
}
EXPORT_SYMBOL(finish_wait);

int default_wake_function(wait_queue_entry_t *entry, unsigned int mode, int sync, void *key)
{
    (void)sync;
    (void)key;
    if (!(entry->mode & mode) || __atomic_exchange_n(&entry->notified, true, __ATOMIC_ACQ_REL))
        return 0;
    if (entry->thread) kthread_wake(entry->thread);
    return 1;
}
EXPORT_SYMBOL(default_wake_function);

int autoremove_wake_function(wait_queue_entry_t *entry, unsigned int mode, int sync, void *key)
{
    int ret = default_wake_function(entry, mode, sync, key);
    if (ret) list_del_init(&entry->entry);
    return ret;
}
EXPORT_SYMBOL(autoremove_wake_function);

/** @brief Run non-sleeping callbacks under the queue lock. A callback may unlink itself. */
int __wake_up(wait_queue_head_t *head, unsigned int mode, int nr, void *key)
{
    unsigned long irq;
    int exclusive = 0;
    struct list_head *pos, *next;
    spin_lock_irqsave(&head->lock, irq);
    list_for_each_safe(pos, next, &head->head) {
        wait_queue_entry_t *entry = list_entry(pos, wait_queue_entry_t, entry);
        unsigned int flags = entry->flags;
        int woke = entry->func(entry, mode, 0, key);
        if (woke < 0) break;
        if (woke && (flags & WQ_FLAG_EXCLUSIVE) && ++exclusive == nr) break;
    }
    spin_unlock_irqrestore(&head->lock, irq);
    return exclusive;
}
EXPORT_SYMBOL(__wake_up);

/** @brief Park only after dropping execution ownership. Kernel threads retain
 * wake-before-park notifications. Scheduler-stack waits dispatch local work.
 */
long __wait_event_schedule(wait_queue_entry_t *entry, long timeout)
{
    if (timeout <= 0) return 0;
    unsigned long start = jiffies;
    bool infinite = timeout == MAX_SCHEDULE_TIMEOUT;
    bool outer = kernel_execution_is_outermost();
    struct kernel_execution_suspend_token token = {0};
    int rc = outer ? kernel_execution_suspend_irqrestore(&token) : 0;
    if (rc) return rc;
    if (!__atomic_load_n(&entry->notified, __ATOMIC_ACQUIRE)) {
        smp_membarrier_poll();
        if (!entry->thread) rc = kthread_wait_tick();
        else if (kthread_should_stop()) rc = kthread_yield();
        else {
            uint64_t deadline = infinite ? UINT64_MAX : start + timeout;
            /* Signal delivery may only touch the task pending mask. Periodic
             * sampling also covers shared process signals and fatal group exit. */
            if (entry->mode & (TASK_INTERRUPTIBLE | TASK_WAKEKILL)) deadline = start + 1;
            rc = kthread_sleep_until(deadline);
        }
    }
    if (outer) {
        int resumed = kernel_execution_resume_irqsave(&token);
        if (resumed) return resumed;
    }
    if (rc) return rc;
    if (infinite) return timeout;
    unsigned long elapsed = jiffies - start;
    return elapsed >= (unsigned long)timeout ? 0 : timeout - (long)elapsed;
}
EXPORT_SYMBOL(__wait_event_schedule);
