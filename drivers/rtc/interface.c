/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/errno.h>
#include "rtc-core.h"

static int read_time_locked(struct rtc_device *rtc, struct rtc_time *tm)
{
    if (!rtc->ops) return -ENODEV;
    if (!rtc->ops->read_time) return -EINVAL;
    *tm = (struct rtc_time){0};
    int rc = rtc->ops->read_time(rtc->dev.parent, tm);
    return rc ? rc : rtc_valid_tm(tm);
}

int rtc_read_time(struct rtc_device *rtc, struct rtc_time *tm)
{
    int rc = mutex_lock_interruptible(&rtc->ops_lock);
    if (rc) return rc;
    rc = read_time_locked(rtc, tm);
    mutex_unlock(&rtc->ops_lock);
    return rc;
}
EXPORT_SYMBOL_GPL(rtc_read_time);

static int check_time(struct rtc_device *rtc, struct rtc_time *tm)
{
    int rc = rtc_valid_tm(tm);
    if (rc || rtc->range_min == (time64_t)rtc->range_max) return rc;
    time64_t value = rtc_tm_to_time64(tm);
    return value < rtc->range_min || (timeu64_t)value > rtc->range_max ? -ERANGE : 0;
}

int rtc_set_time(struct rtc_device *rtc, struct rtc_time *tm)
{
    int rc = check_time(rtc, tm);
    if (rc) return rc;
    rc = mutex_lock_interruptible(&rtc->ops_lock);
    if (rc) return rc;
    rc = !rtc->ops ? -ENODEV : !rtc->ops->set_time ? -EINVAL :
         rtc->ops->set_time(rtc->dev.parent, tm);
    if (!rc && timerqueue_getnext(&rtc->timerqueue))
        schedule_work(&rtc->irqwork);
    mutex_unlock(&rtc->ops_lock);
    return rc;
}
EXPORT_SYMBOL_GPL(rtc_set_time);

int rtc_read_offset(struct rtc_device *rtc, long *offset)
{
    mutex_lock(&rtc->ops_lock);
    int rc = !rtc->ops ? -ENODEV : !rtc->ops->read_offset ? -EINVAL :
             rtc->ops->read_offset(rtc->dev.parent, offset);
    mutex_unlock(&rtc->ops_lock);
    return rc;
}
EXPORT_SYMBOL_GPL(rtc_read_offset);

int rtc_set_offset(struct rtc_device *rtc, long offset)
{
    mutex_lock(&rtc->ops_lock);
    int rc = !rtc->ops ? -ENODEV : !rtc->ops->set_offset ? -EINVAL :
             rtc->ops->set_offset(rtc->dev.parent, offset);
    mutex_unlock(&rtc->ops_lock);
    return rc;
}
EXPORT_SYMBOL_GPL(rtc_set_offset);

int __rtc_read_alarm(struct rtc_device *rtc, struct rtc_wkalrm *alarm)
{
    mutex_lock(&rtc->ops_lock);
    *alarm = (struct rtc_wkalrm){0};
    int rc = !rtc->ops ? -ENODEV : !rtc->ops->read_alarm ? -EINVAL :
             rtc->ops->read_alarm(rtc->dev.parent, alarm);
    mutex_unlock(&rtc->ops_lock);
    return rc;
}

int rtc_read_alarm(struct rtc_device *rtc, struct rtc_wkalrm *alarm)
{
    mutex_lock(&rtc->ops_lock);
    int rc = !rtc->ops ? -ENODEV : !rtc->ops->read_alarm ? -EINVAL : 0;
    if (!rc) {
        *alarm = (struct rtc_wkalrm){ .enabled = rtc->aie_timer.enabled };
        alarm->time = rtc_ktime_to_tm(rtc->aie_timer.node.expires);
    }
    mutex_unlock(&rtc->ops_lock);
    return rc;
}
EXPORT_SYMBOL_GPL(rtc_read_alarm);

static int program_alarm(struct rtc_device *rtc)
{
    if (!rtc->ops) return -ENODEV;
    struct timerqueue_node *node = timerqueue_getnext(&rtc->timerqueue);
    if (!node)
        return rtc->ops->alarm_irq_enable ? rtc->ops->alarm_irq_enable(rtc->dev.parent, 0) : 0;
    if (!rtc->ops->set_alarm) return -EINVAL;
    struct rtc_wkalrm alarm = { .enabled = 1, .time = rtc_ktime_to_tm(node->expires) };
    struct rtc_time now;
    int rc = read_time_locked(rtc, &now);
    if (rc) return rc;
    if (rtc_tm_sub(&alarm.time, &now) <= 0) return -ETIME;
    return rtc->ops->set_alarm(rtc->dev.parent, &alarm);
}

/* Under ops_lock the earliest timer owns the hardware comparator. Preserve
 * the previous deadline when a driver cannot program a replacement. */
static int change_timer(struct rtc_device *rtc, struct rtc_timer *timer,
                        ktime_t expires, ktime_t period, bool enabled)
{
    struct timerqueue_node *first = timerqueue_getnext(&rtc->timerqueue);
    bool active = timer->enabled;
    ktime_t old = timer->node.expires, old_period = timer->period;
    if (active) timerqueue_del(&rtc->timerqueue, &timer->node);
    timer->node.expires = expires;
    timer->period = period;
    timer->enabled = enabled;
    if (enabled) timerqueue_add(&rtc->timerqueue, &timer->node);
    if (first != &timer->node && first == timerqueue_getnext(&rtc->timerqueue)) return 0;
    int rc = program_alarm(rtc);
    if (rc == -ETIME) {
        schedule_work(&rtc->irqwork);
        return 0;
    }
    if (rc) {
        if (enabled) timerqueue_del(&rtc->timerqueue, &timer->node);
        timer->node.expires = old;
        timer->period = old_period;
        timer->enabled = active;
        if (active) timerqueue_add(&rtc->timerqueue, &timer->node);
        if (first) (void)program_alarm(rtc);
    }
    return rc;
}

int rtc_set_alarm(struct rtc_device *rtc, struct rtc_wkalrm *alarm)
{
    if (!test_bit(RTC_FEATURE_ALARM, rtc->features)) return -EINVAL;
    int rc = check_time(rtc, &alarm->time);
    if (rc) return rc;
    mutex_lock(&rtc->ops_lock);
    if (!rtc->ops) rc = -ENODEV;
    else rc = change_timer(rtc, &rtc->aie_timer, rtc_tm_to_ktime(alarm->time), 0, alarm->enabled);
    mutex_unlock(&rtc->ops_lock);
    return rc;
}
EXPORT_SYMBOL_GPL(rtc_set_alarm);

int rtc_alarm_irq_enable(struct rtc_device *rtc, unsigned int enabled)
{
    if (!test_bit(RTC_FEATURE_ALARM, rtc->features)) return -EINVAL;
    mutex_lock(&rtc->ops_lock);
    int rc = rtc->ops ? 0 : -ENODEV;
    if (!rc && rtc->aie_timer.enabled != !!enabled)
        rc = change_timer(rtc, &rtc->aie_timer, rtc->aie_timer.node.expires, 0, enabled);
    mutex_unlock(&rtc->ops_lock);
    return rc;
}
EXPORT_SYMBOL_GPL(rtc_alarm_irq_enable);

int rtc_update_irq_enable(struct rtc_device *rtc, unsigned int enabled)
{
    if (!test_bit(RTC_FEATURE_UPDATE_INTERRUPT, rtc->features) ||
        !test_bit(RTC_FEATURE_ALARM, rtc->features)) return -EINVAL;
    mutex_lock(&rtc->ops_lock);
    int rc = rtc->ops ? 0 : -ENODEV;
    if (!rc && rtc->uie_rtctimer.enabled != !!enabled) {
        struct rtc_time now;
        if (enabled) rc = read_time_locked(rtc, &now);
        if (!rc) rc = change_timer(rtc, &rtc->uie_rtctimer,
                                    enabled ? rtc_tm_to_ktime(now) + NSEC_PER_SEC : 0,
                                    NSEC_PER_SEC, enabled);
    }
    mutex_unlock(&rtc->ops_lock);
    return rc;
}
EXPORT_SYMBOL_GPL(rtc_update_irq_enable);

void rtc_timer_init(struct rtc_timer *timer, void (*func)(struct rtc_device *), struct rtc_device *rtc)
{
    *timer = (struct rtc_timer){ .func = func, .rtc = rtc };
    timerqueue_init(&timer->node);
}

int rtc_timer_start(struct rtc_device *rtc, struct rtc_timer *timer, ktime_t expires, ktime_t period)
{
    mutex_lock(&rtc->ops_lock);
    int rc = change_timer(rtc, timer, expires, period, true);
    mutex_unlock(&rtc->ops_lock);
    return rc;
}

void rtc_timer_cancel(struct rtc_device *rtc, struct rtc_timer *timer)
{
    mutex_lock(&rtc->ops_lock);
    if (timer->enabled) (void)change_timer(rtc, timer, timer->node.expires, timer->period, false);
    mutex_unlock(&rtc->ops_lock);
}

void rtc_handle_legacy_irq(struct rtc_device *rtc, int num, int mode)
{
    unsigned long flags;
    spin_lock_irqsave(&rtc->irq_lock, flags);
    rtc->irq_data += (unsigned long)num << 8;
    rtc->irq_data |= mode | RTC_IRQF;
    spin_unlock_irqrestore(&rtc->irq_lock, flags);
    wake_up_interruptible(&rtc->irq_queue);
}

void rtc_aie_update_irq(struct rtc_device *rtc) { rtc_handle_legacy_irq(rtc, 1, RTC_AF); }
void rtc_uie_update_irq(struct rtc_device *rtc) { rtc_handle_legacy_irq(rtc, 1, RTC_UF); }

void rtc_timer_do_work(struct work_struct *work)
{
    struct rtc_device *rtc = container_of(work, struct rtc_device, irqwork);
    mutex_lock(&rtc->ops_lock);
    struct rtc_time now;
    while (!read_time_locked(rtc, &now)) {
        ktime_t time = rtc_tm_to_ktime(now);
        struct timerqueue_node *next;
        while ((next = timerqueue_getnext(&rtc->timerqueue)) && next->expires <= time) {
            struct rtc_timer *t = container_of(next, struct rtc_timer, node);
            timerqueue_del(&rtc->timerqueue, next);
            t->enabled = 0;
            if (t->func) t->func(t->rtc);
            if (t->period > 0) {
                t->node.expires += ((time - next->expires) / t->period + 1) * t->period;
                t->enabled = 1;
                timerqueue_add(&rtc->timerqueue, &t->node);
            }
        }
        if (program_alarm(rtc) != -ETIME) break;
    }
    mutex_unlock(&rtc->ops_lock);
}

void rtc_update_irq(struct rtc_device *rtc, unsigned long num, unsigned long events)
{
    (void)num;
    (void)events;
    if (!IS_ERR_OR_NULL(rtc) && rtc->ops) schedule_work(&rtc->irqwork);
}
EXPORT_SYMBOL_GPL(rtc_update_irq);

enum hrtimer_restart rtc_pie_update_irq(struct hrtimer *timer)
{
    struct rtc_device *rtc = container_of(timer, struct rtc_device, pie_timer);
    u64 ticks = hrtimer_forward_now(timer, NSEC_PER_SEC / rtc->irq_freq);
    rtc_handle_legacy_irq(rtc, ticks, RTC_PF);
    return HRTIMER_RESTART;
}

int rtc_irq_set_state(struct rtc_device *rtc, int enabled)
{
    mutex_lock(&rtc->ops_lock);
    if (!rtc->ops) { mutex_unlock(&rtc->ops_lock); return -ENODEV; }
    hrtimer_cancel(&rtc->pie_timer);
    rtc->pie_enabled = !!enabled;
    if (enabled)
        hrtimer_start(&rtc->pie_timer, NSEC_PER_SEC / rtc->irq_freq, HRTIMER_MODE_REL);
    mutex_unlock(&rtc->ops_lock);
    return 0;
}

int rtc_irq_set_freq(struct rtc_device *rtc, int freq)
{
    if (freq <= 0 || freq > RTC_MAX_FREQ || (freq & (freq - 1))) return -EINVAL;
    mutex_lock(&rtc->ops_lock);
    if (!rtc->ops) { mutex_unlock(&rtc->ops_lock); return -ENODEV; }
    if (rtc->pie_enabled) hrtimer_cancel(&rtc->pie_timer);
    rtc->irq_freq = freq;
    if (rtc->pie_enabled)
        hrtimer_start(&rtc->pie_timer, NSEC_PER_SEC / freq, HRTIMER_MODE_REL);
    mutex_unlock(&rtc->ops_lock);
    return 0;
}
