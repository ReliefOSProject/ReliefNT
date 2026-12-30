/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/timer.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/sched/signal.h>
#include <reliefnt/kthread.h>
#include <reliefnt/lock.h>
#include <linux/spinlock.h>
#include <linux/export.h>
#include <asm/processor.h>

/* The global tick is delivered by one CPU. Keep equal deadlines FIFO.
 * Detach before calling a function so it can rearm or free its timer. */
static DEFINE_SPINLOCK(timer_lock);
static HLIST_HEAD(timers);
static struct timer_list *running_timer;

void init_timer_key(struct timer_list *timer, void (*fn)(struct timer_list *),
                    unsigned int flags, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    *timer = (struct timer_list)__TIMER_INITIALIZER(fn, flags & TIMER_INIT_FLAGS);
}
EXPORT_SYMBOL(init_timer_key);

enum timer_mod { ADD, MOD, MOD_PENDING, REDUCE };

static int update_timer(struct timer_list *timer, unsigned long expires, enum timer_mod how)
{
    unsigned long flags;
    spin_lock_irqsave(&timer_lock, flags);
    int pending = timer_pending(timer);
    if (!timer->function || (!pending && how == MOD_PENDING)) goto out;
    if (pending) {
        if (how == ADD || timer->expires == expires ||
            (how == REDUCE && time_after_eq(expires, timer->expires))) goto out;
        hlist_del_init(&timer->entry);
    }
    timer->expires = expires;
    struct timer_list *entry, *prev = NULL;
    hlist_for_each_entry(entry, &timers, entry) {
        if (time_before(expires, entry->expires)) break;
        prev = entry;
    }
    if (prev) hlist_add_behind(&timer->entry, &prev->entry);
    else hlist_add_head(&timer->entry, &timers);
out:
    spin_unlock_irqrestore(&timer_lock, flags);
    return pending;
}

void add_timer(struct timer_list *timer) { update_timer(timer, timer->expires, ADD); }
EXPORT_SYMBOL(add_timer);
int mod_timer(struct timer_list *timer, unsigned long expires)
{
    return update_timer(timer, expires, MOD);
}
EXPORT_SYMBOL(mod_timer);
int mod_timer_pending(struct timer_list *timer, unsigned long expires)
{
    return update_timer(timer, expires, MOD_PENDING);
}
EXPORT_SYMBOL(mod_timer_pending);
int timer_reduce(struct timer_list *timer, unsigned long expires)
{
    return update_timer(timer, expires, REDUCE);
}
EXPORT_SYMBOL(timer_reduce);

static int detach_timer(struct timer_list *timer, bool shutdown, bool sync)
{
    unsigned long flags;
    spin_lock_irqsave(&timer_lock, flags);
    int ret;
    if (shutdown) timer->function = NULL;
    if (sync && running_timer == timer) ret = -1;
    else {
        ret = timer_pending(timer);
        hlist_del_init(&timer->entry);
    }
    spin_unlock_irqrestore(&timer_lock, flags);
    return ret;
}
int timer_delete(struct timer_list *timer) { return detach_timer(timer, false, false); }
EXPORT_SYMBOL(timer_delete);
int timer_shutdown(struct timer_list *timer) { return detach_timer(timer, true, false); }
EXPORT_SYMBOL(timer_shutdown);
int try_to_del_timer_sync(struct timer_list *timer) { return detach_timer(timer, false, true); }
EXPORT_SYMBOL(try_to_del_timer_sync);

static int delete_sync(struct timer_list *timer, bool shutdown)
{
    int ret;
    while ((ret = detach_timer(timer, shutdown, true)) < 0)
        cpu_relax();
    return ret;
}

/** @brief Wait until no callback is running and detach any pending expiry.
 * @param timer Live timer. Do not hold locks needed by its callback.
 * @return One if dequeued, zero for an inactive timer.
 */
int timer_delete_sync(struct timer_list *timer) { return delete_sync(timer, false); }
EXPORT_SYMBOL(timer_delete_sync);

/** @brief Block all further rearms, then drain a timer before freeing its owner.
 * @param timer Live timer, may be inactive. @return One if pending, else zero.
 */
int timer_shutdown_sync(struct timer_list *timer) { return delete_sync(timer, true); }
EXPORT_SYMBOL(timer_shutdown_sync);

/** @brief Dispatch expired timers from the clock interrupt without holding the queue lock. */
void run_local_timers(void)
{
    unsigned long flags, now = jiffies;
    spin_lock_irqsave(&timer_lock, flags);
    for (unsigned int i = 0; i < 256 && !hlist_empty(&timers) && !running_timer; ++i) {
        struct timer_list *timer = hlist_entry(timers.first, struct timer_list, entry);
        if (time_after(timer->expires, now)) break;
        hlist_del_init(&timer->entry);
        void (*fn)(struct timer_list *) = timer->function;
        if (!fn) continue;
        running_timer = timer;
        spin_unlock_irqrestore(&timer_lock, flags);
        fn(timer);
        spin_lock_irqsave(&timer_lock, flags);
        running_timer = NULL;
    }
    spin_unlock_irqrestore(&timer_lock, flags);
}

/* Drivers can be called either on a retained kernel stack or directly from
 * a system call. In both cases the dispatcher must be able to make progress
 * while the caller is asleep. Never halt a CPU with the writer held. */
static long timeout_state(long timeout, unsigned int state)
{
    if (timeout <= 0) return 0;
    bool infinite = timeout == MAX_SCHEDULE_TIMEOUT;
    unsigned long start = jiffies;
    struct task_struct *task = state & (TASK_INTERRUPTIBLE | TASK_WAKEKILL) ? sched_current_task() : NULL;
    struct kernel_execution_suspend_token token = {0};
    if (kernel_execution_is_outermost() && kernel_execution_suspend_irqrestore(&token))
        return timeout;

    for (;;) {
        unsigned long elapsed = jiffies - start;
        if ((!infinite && elapsed >= (unsigned long)timeout) ||
            (task && signal_pending_state(state, task))) break;
        int ret;
        if (!kthread_current()) ret = kthread_wait_tick();
        else if (kthread_should_stop()) ret = kthread_yield();
        else {
            ret = kthread_sleep_until(task ? jiffies + 1 :
                                       infinite ? UINT64_MAX : start + timeout);
            if (!ret && !task) break;
        }
        if (ret) {
            /* Early init may have no schedulable context or timer IRQ. */
            if (!infinite) {
                mdelay(((unsigned long)timeout - elapsed) * (1000 / HZ));
                timeout = 0;
            }
            break;
        }
    }
    if (token.active && kernel_execution_resume_irqsave(&token)) __builtin_trap();
    if (infinite) return MAX_SCHEDULE_TIMEOUT;
    long remaining = timeout - (long)(jiffies - start);
    return remaining > 0 ? remaining : 0;
}

long schedule_timeout_uninterruptible(long timeout)
{
    return timeout_state(timeout, TASK_UNINTERRUPTIBLE);
}
EXPORT_SYMBOL(schedule_timeout_uninterruptible);

long schedule_timeout_interruptible(long timeout)
{
    return timeout_state(timeout, TASK_INTERRUPTIBLE);
}
EXPORT_SYMBOL(schedule_timeout_interruptible);

long schedule_timeout_killable(long timeout)
{
    return timeout_state(timeout, TASK_KILLABLE);
}
EXPORT_SYMBOL(schedule_timeout_killable);

long schedule_timeout_idle(long timeout)
{
    return timeout_state(timeout, TASK_UNINTERRUPTIBLE);
}
EXPORT_SYMBOL(schedule_timeout_idle);

/** @brief Sleep on the tick queue when it can meet the requested range.
 * Sub-tick delays use the calibrated architecture delay loop.
 */
void usleep_range_state(unsigned long min, unsigned long max, unsigned int state)
{
    const unsigned long tick = (1000000UL + HZ - 1) / HZ;
    if (max < min) max = min;
    if (max < tick || min > UINT32_MAX || irqs_disabled()) {
        udelay(min);
        return;
    }
    ktime_t start = ktime_get();
    unsigned long ticks = usecs_to_jiffies(min);
    if (ticks && ticks * tick > max) --ticks;
    if (ticks) timeout_state(ticks, state);
    s64 elapsed = ktime_us_delta(ktime_get(), start);
    if (elapsed < (s64)min) udelay(min - (elapsed > 0 ? (unsigned long)elapsed : 0));
}
EXPORT_SYMBOL(usleep_range_state);

void msleep(unsigned int msecs)
{
    if (!msecs) return;
    /* Account for the partial first tick on this low-resolution clock. */
    long left = msecs_to_jiffies(msecs) + 1;
    do left = schedule_timeout_uninterruptible(left); while (left);
}
EXPORT_SYMBOL(msleep);

unsigned long msleep_interruptible(unsigned int msecs)
{
    if (!msecs) return 0;
    long left = msecs_to_jiffies(msecs) + 1;
    while (left && !signal_pending(sched_current_task()))
        left = schedule_timeout_interruptible(left);
    return jiffies_to_msecs(left);
}
EXPORT_SYMBOL(msleep_interruptible);
