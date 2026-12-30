/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_JIFFIES_H
#define RELIEFNT_LINUX_JIFFIES_H
#include <reliefnt/time.h>

#define HZ RELIEFNT_TICK_HZ
#define MAX_JIFFY_OFFSET ((__LONG_MAX__ >> 1) - 1)
#define jiffies ((unsigned long)time_ticks())

static inline uint64_t get_jiffies_64(void)
{
    return time_ticks();
}

/* Round deadlines up. Even the largest unsigned input fits in 64 bits at
 * the kernel tick rate. Linux reserves negative milliseconds for infinity. */
static inline unsigned long msecs_to_jiffies(unsigned int m)
{
    return (int)m < 0 ? MAX_JIFFY_OFFSET : ((uint64_t)m * HZ + 999) / 1000;
}

static inline unsigned long usecs_to_jiffies(unsigned int u)
{
    return ((uint64_t)u * HZ + 999999) / 1000000;
}

static inline unsigned int jiffies_to_msecs(unsigned long ticks)
{
    return ticks * (1000 / HZ);
}

static inline unsigned int jiffies_to_usecs(unsigned long ticks)
{
    return ticks * (1000000 / HZ);
}

#define time_after(a, b) ((long)((unsigned long)(b) - (unsigned long)(a)) < 0)
#define time_before(a, b) time_after(b, a)
#define time_after_eq(a, b) ((long)((unsigned long)(a) - (unsigned long)(b)) >= 0)
#define time_before_eq(a, b) time_after_eq(b, a)
#endif
