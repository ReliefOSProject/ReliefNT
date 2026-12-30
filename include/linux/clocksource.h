/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_CLOCKSOURCE_H
#define _LINUX_CLOCKSOURCE_H
#include <linux/types.h>
#include <linux/list.h>
#include <linux/time.h>
#define CLOCKSOURCE_MASK(bits) (~0ULL >> (64 - (bits)))
#define CLOCK_SOURCE_IS_CONTINUOUS 0x01
#define CLOCK_SOURCE_MUST_VERIFY 0x02
#define CLOCK_SOURCE_VALID_FOR_HRES 0x20
#define CLOCK_SOURCE_UNSTABLE 0x40
#define CLOCK_SOURCE_SUSPEND_NONSTOP 0x80

struct module;
struct clocksource {
    u64 (*read)(struct clocksource *cs);
    u64 mask;
    u32 mult, shift;
    u64 max_idle_ns;
    u32 maxadj;
    u64 max_cycles;
    const char *name;
    struct list_head list;
    int rating;
    int (*enable)(struct clocksource *cs);
    void (*disable)(struct clocksource *cs);
    void (*suspend)(struct clocksource *cs);
    void (*resume)(struct clocksource *cs);
    unsigned long flags;
    struct module *owner;
};

static inline u64 clocksource_cyc2ns(u64 cycles, u32 mult, u32 shift)
{
    return cycles * mult >> shift;
}
static inline u32 clocksource_hz2mult(u32 hz, u32 shift)
{
    return (((u64)NSEC_PER_SEC << shift) + hz / 2) / hz;
}
static inline u32 clocksource_khz2mult(u32 khz, u32 shift)
{
    return (((u64)NSEC_PER_MSEC << shift) + khz / 2) / khz;
}
void clocks_calc_mult_shift(u32 *mult, u32 *shift, u32 from, u32 to, u32 maxsec);
int __clocksource_register_scale(struct clocksource *cs, u32 scale, u32 freq);
int clocksource_unregister(struct clocksource *cs);
void clocksource_change_rating(struct clocksource *cs, int rating);
static inline int clocksource_register_hz(struct clocksource *cs, u32 hz)
{
    return __clocksource_register_scale(cs, 1, hz);
}
static inline int clocksource_register_khz(struct clocksource *cs, u32 khz)
{
    return __clocksource_register_scale(cs, 1000, khz);
}
#endif
