/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_KTIME_H
#define RELIEFNT_LINUX_KTIME_H
#include <linux/types.h>
#include <linux/time.h>
#include <reliefnt/time.h>
typedef s64 ktime_t;
#define KTIME_MAX INT64_MAX
static inline ktime_t ktime_set(s64 secs, unsigned long nsecs)
{
    if (secs >= KTIME_MAX / NSEC_PER_SEC) return KTIME_MAX;
    return secs * NSEC_PER_SEC + nsecs;
}
static inline s64 ktime_to_ns(ktime_t t) { return t; }
static inline s64 ktime_to_us(ktime_t t) { return t / 1000; }
static inline s64 ktime_us_delta(ktime_t later, ktime_t earlier)
{
    return ktime_to_us(later - earlier);
}
static inline ktime_t ns_to_ktime(u64 ns) { return (ktime_t)ns; }
static inline ktime_t ktime_get(void)
{
    struct linux_timespec now = {0};
    (void)time_clock_get(LINUX_CLOCK_MONOTONIC, &now);
    return time_timespec_ns(now.tv_sec, now.tv_nsec);
}
static inline u64 ktime_get_ns(void) { return (u64)ktime_get(); }
static inline ktime_t ktime_get_real(void)
{
    struct linux_timespec now = {0};
    (void)time_clock_get(LINUX_CLOCK_REALTIME, &now);
    return time_timespec_ns(now.tv_sec, now.tv_nsec);
}
static inline u64 ktime_get_real_ns(void) { return (u64)ktime_get_real(); }
static inline ktime_t ktime_get_boottime(void)
{
    struct linux_timespec now = {0};
    (void)time_clock_get(LINUX_CLOCK_BOOTTIME, &now);
    return time_timespec_ns(now.tv_sec, now.tv_nsec);
}
static inline u64 ktime_get_boottime_ns(void) { return (u64)ktime_get_boottime(); }
#endif
