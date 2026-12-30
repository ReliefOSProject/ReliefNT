/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include <linux/export.h>
#include <linux/hrtimer.h>

/* The system tick advances all three bases. Relative CLOCK_REALTIME timers
 * use monotonic time so wall clock changes affect only absolute deadlines. */
static DEFINE_SPINLOCK(hrtimer_lock);
static struct hrtimer_clock_base bases[] = {
    { .index = 0, .clockid = CLOCK_MONOTONIC, .get_time = ktime_get },
    { .index = 1, .clockid = CLOCK_REALTIME, .get_time = ktime_get_real },
    { .index = 2, .clockid = CLOCK_BOOTTIME, .get_time = ktime_get_boottime },
};

void hrtimer_init(struct hrtimer *timer, int clock, enum hrtimer_mode mode)
{
    int index = clock == CLOCK_BOOTTIME ? 2 :
                clock == CLOCK_REALTIME && !(mode & HRTIMER_MODE_REL) ? 1 : 0;
    *timer = (struct hrtimer){
        .base = &bases[index],
        .is_soft = !!(mode & HRTIMER_MODE_SOFT),
        .is_hard = !!(mode & HRTIMER_MODE_HARD),
    };
    timerqueue_init(&timer->node);
}
EXPORT_SYMBOL_GPL(hrtimer_init);

static void enqueue(struct hrtimer *timer)
{
    timerqueue_add(&timer->base->active, &timer->node);
    __atomic_store_n(&timer->state, HRTIMER_STATE_ENQUEUED, __ATOMIC_RELEASE);
}

static bool dequeue(struct hrtimer *timer)
{
    if (!hrtimer_is_queued(timer)) return false;
    timerqueue_del(&timer->base->active, &timer->node);
    __atomic_store_n(&timer->state, HRTIMER_STATE_INACTIVE, __ATOMIC_RELEASE);
    return true;
}

void hrtimer_start_range_ns(struct hrtimer *timer, ktime_t tim, u64 delta_ns,
                            enum hrtimer_mode mode)
{
    unsigned long flags;
    spin_lock_irqsave(&hrtimer_lock, flags);
    dequeue(timer);
    timer->is_rel = !!(mode & HRTIMER_MODE_REL);
    if (timer->is_rel) {
        ktime_t now = timer->base->get_time();
        tim = tim > KTIME_MAX - now ? KTIME_MAX : now + tim;
    }
    hrtimer_set_expires_range_ns(timer, tim, delta_ns);
    enqueue(timer);
    spin_unlock_irqrestore(&hrtimer_lock, flags);
}
EXPORT_SYMBOL_GPL(hrtimer_start_range_ns);

int hrtimer_try_to_cancel(struct hrtimer *timer)
{
    unsigned long flags;
    spin_lock_irqsave(&hrtimer_lock, flags);
    int rc = hrtimer_callback_running(timer) ? -1 : (int)dequeue(timer);
    spin_unlock_irqrestore(&hrtimer_lock, flags);
    return rc;
}
EXPORT_SYMBOL_GPL(hrtimer_try_to_cancel);

int hrtimer_cancel(struct hrtimer *timer)
{
    int rc;
    while ((rc = hrtimer_try_to_cancel(timer)) < 0)
        cpu_relax();
    return rc;
}
EXPORT_SYMBOL_GPL(hrtimer_cancel);

bool hrtimer_active(const struct hrtimer *timer)
{
    unsigned long flags;
    spin_lock_irqsave(&hrtimer_lock, flags);
    bool active = hrtimer_is_queued(timer) || timer->base->running == timer;
    spin_unlock_irqrestore(&hrtimer_lock, flags);
    return active;
}
EXPORT_SYMBOL_GPL(hrtimer_active);

u64 hrtimer_forward(struct hrtimer *timer, ktime_t now, ktime_t interval)
{
    ktime_t expiry = hrtimer_get_expires(timer);
    if (interval <= 0 || expiry > now || hrtimer_is_queued(timer)) return 0;
    u64 elapsed = (u64)now - (u64)expiry;
    u64 periods = elapsed / (u64)interval + 1;
    if (!periods || periods > ((u64)KTIME_MAX - (u64)expiry) / (u64)interval)
        hrtimer_set_expires(timer, KTIME_MAX);
    else
        hrtimer_add_expires_ns(timer, periods * interval);
    return periods;
}
EXPORT_SYMBOL_GPL(hrtimer_forward);

void hrtimer_run_queues(void)
{
    unsigned long flags;
    spin_lock_irqsave(&hrtimer_lock, flags);
    for (unsigned int i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
        struct hrtimer_clock_base *base = &bases[i];
        if (!timerqueue_getnext(&base->active) || base->running) continue;
        ktime_t now = base->get_time();
        for (;;) {
            struct timerqueue_node *node = timerqueue_getnext(&base->active);
            if (!node) break;
            struct hrtimer *timer = container_of(node, struct hrtimer, node);
            if (timer->_softexpires > now) break;
            __atomic_store_n(&base->running, timer, __ATOMIC_RELEASE);
            dequeue(timer);
            timer->is_rel = 0;
            spin_unlock_irqrestore(&hrtimer_lock, flags);
            enum hrtimer_restart result = timer->function(timer);
            spin_lock_irqsave(&hrtimer_lock, flags);
            /* A non-restarting callback may have freed its enclosing object. */
            if (result == HRTIMER_RESTART && !hrtimer_is_queued(timer)) enqueue(timer);
            __atomic_store_n(&base->running, NULL, __ATOMIC_RELEASE);
        }
    }
    spin_unlock_irqrestore(&hrtimer_lock, flags);
}
