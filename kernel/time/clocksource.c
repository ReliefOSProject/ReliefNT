/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clocksource.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include "timekeeping_internal.h"

static LIST_HEAD(clocksource_list);
static DEFINE_MUTEX(clocksource_mutex);
static DEFINE_RAW_SPINLOCK(clocksource_lock);
static struct clocksource *curr_clocksource;
static u64 cycle_last, elapsed_ns, fraction;

/** @brief Choose the most precise multiplier that fits the requested interval. */
void clocks_calc_mult_shift(u32 *mult, u32 *shift, u32 from, u32 to, u32 maxsec)
{
    u64 cycles = (u64)from * maxsec;
    for (int bits = 32; bits >= 0; --bits) {
        u64 m = (((u64)to << bits) + from / 2) / from;
        if (m <= UINT32_MAX && (!cycles || m <= UINT64_MAX / cycles)) {
            *mult = m;
            *shift = bits;
            return;
        }
    }
    *mult = *shift = 0;
}
EXPORT_SYMBOL_GPL(clocks_calc_mult_shift);

static void clocksource_advance(void)
{
    struct clocksource *cs = curr_clocksource;
    if (!cs) return;
    u64 now = cs->read(cs);
    u64 delta = (now - cycle_last) & cs->mask;
    cycle_last = now;
    if (delta > cs->max_cycles) delta = cs->max_cycles;
    u64 scaled = delta * cs->mult + fraction;
    elapsed_ns += scaled >> cs->shift;
    fraction = scaled & ((1ULL << cs->shift) - 1);
}

/* The first interrupt can arrive long after the first AML method ran. Keep
 * elapsed time across source switches and the handoff to periodic timekeeping. */
u64 clocksource_read_ns(void)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&clocksource_lock, flags);
    clocksource_advance();
    u64 now = elapsed_ns;
    raw_spin_unlock_irqrestore(&clocksource_lock, flags);
    return now;
}

static void clocksource_select(void)
{
    struct clocksource *cs, *best = NULL;
    list_for_each_entry(cs, &clocksource_list, list) {
        if (cs->flags & CLOCK_SOURCE_UNSTABLE) continue;
        if (!best || cs->rating > best->rating) best = cs;
    }
    struct clocksource *prev = curr_clocksource;
    if (best == prev) return;
    if (best && best->enable && best->enable(best)) {
        best->flags |= CLOCK_SOURCE_UNSTABLE;
        clocksource_select();
        return;
    }
    unsigned long flags;
    raw_spin_lock_irqsave(&clocksource_lock, flags);
    clocksource_advance();
    curr_clocksource = best;
    cycle_last = best ? best->read(best) : 0;
    fraction = 0;
    raw_spin_unlock_irqrestore(&clocksource_lock, flags);
    if (prev && prev->disable) prev->disable(prev);
}

/** @brief Register a clocksource with the counter frequency in scaled Hertz. */
int __clocksource_register_scale(struct clocksource *cs, u32 scale, u32 freq)
{
    if (!cs || !cs->name || !cs->read || !cs->mask || !freq || !scale ||
        scale > NSEC_PER_SEC) return -EINVAL;
    mutex_lock(&clocksource_mutex);
    struct clocksource *other;
    list_for_each_entry(other, &clocksource_list, list) {
        if (cs == other) {
            mutex_unlock(&clocksource_mutex);
            return -EBUSY;
        }
    }
    u64 seconds = cs->mask / freq / scale;
    if (!seconds) seconds = 1;
    if (seconds > 600) seconds = 600;
    clocks_calc_mult_shift(&cs->mult, &cs->shift, freq, NSEC_PER_SEC / scale, seconds * scale);
    if (!cs->mult) {
        mutex_unlock(&clocksource_mutex);
        return -ERANGE;
    }
    cs->maxadj = ((u64)cs->mult * 11) / 100;
    cs->max_cycles = (UINT64_MAX - (1ULL << cs->shift)) / ((u64)cs->mult + cs->maxadj);
    if (cs->max_cycles > cs->mask) cs->max_cycles = cs->mask;
    cs->max_idle_ns = clocksource_cyc2ns(cs->max_cycles, cs->mult - cs->maxadj, cs->shift) / 2;
    list_add_tail(&cs->list, &clocksource_list);
    clocksource_select();
    mutex_unlock(&clocksource_mutex);
    return 0;
}
EXPORT_SYMBOL_GPL(__clocksource_register_scale);

/** @brief Re-evaluate the active clock after a change of quality. */
void clocksource_change_rating(struct clocksource *cs, int rating)
{
    mutex_lock(&clocksource_mutex);
    cs->rating = rating;
    clocksource_select();
    mutex_unlock(&clocksource_mutex);
}
EXPORT_SYMBOL_GPL(clocksource_change_rating);

/** @brief Stop reading a clock before its owner releases the device. */
int clocksource_unregister(struct clocksource *cs)
{
    int rc = -ENOENT;
    mutex_lock(&clocksource_mutex);
    struct clocksource *other;
    list_for_each_entry(other, &clocksource_list, list) {
        if (other != cs) continue;
        list_del_init(&cs->list);
        clocksource_select();
        rc = 0;
        break;
    }
    mutex_unlock(&clocksource_mutex);
    return rc;
}
EXPORT_SYMBOL_GPL(clocksource_unregister);
