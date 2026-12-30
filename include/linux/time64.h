/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_TIME64_H
#define _LINUX_TIME64_H
#include <linux/types.h>

typedef s64 time64_t;
typedef u64 timeu64_t;
struct timespec64 {
    time64_t tv_sec;
    long tv_nsec;
};
#define TIME64_MAX INT64_MAX
#define TIME64_MIN INT64_MIN
#define MSEC_PER_SEC 1000L
#define USEC_PER_MSEC 1000L
#define NSEC_PER_USEC 1000L
#define NSEC_PER_MSEC 1000000L
#define USEC_PER_SEC 1000000L
#define NSEC_PER_SEC 1000000000L

static inline bool is_leap_year(unsigned int year)
{
    return !(year % 4) && (year % 100 || !(year % 400));
}
static inline s64 timespec64_to_ns(const struct timespec64 *ts)
{
    if (ts->tv_sec > TIME64_MAX / NSEC_PER_SEC) return TIME64_MAX;
    if (ts->tv_sec < TIME64_MIN / NSEC_PER_SEC) return TIME64_MIN;
    s64 n = ts->tv_sec * NSEC_PER_SEC;
    if (ts->tv_nsec > 0 && n > TIME64_MAX - ts->tv_nsec) return TIME64_MAX;
    return n + ts->tv_nsec;
}
static inline struct timespec64 ns_to_timespec64(s64 ns)
{
    struct timespec64 ts = { ns / NSEC_PER_SEC, ns % NSEC_PER_SEC };
    if (ts.tv_nsec < 0) { --ts.tv_sec; ts.tv_nsec += NSEC_PER_SEC; }
    return ts;
}
time64_t mktime64(unsigned int year, unsigned int mon, unsigned int day,
                  unsigned int hour, unsigned int min, unsigned int sec);
void read_persistent_clock64(struct timespec64 *ts);
#endif
