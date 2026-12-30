/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/rtc.h>
#include <linux/errno.h>
#include <linux/export.h>

static const unsigned short month_start[] = {
    0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365,
};

int rtc_month_days(unsigned int month, unsigned int year)
{
    if (month >= 12) return 0;
    return month_start[month + 1] - month_start[month] + (month == 1 && is_leap_year(year));
}
EXPORT_SYMBOL(rtc_month_days);

int rtc_year_days(unsigned int day, unsigned int month, unsigned int year)
{
    if (month >= 12) return -EINVAL;
    return month_start[month] + day - 1 + (month > 1 && is_leap_year(year));
}
EXPORT_SYMBOL(rtc_year_days);

int rtc_valid_tm(struct rtc_time *tm)
{
    if (tm->tm_year < 70 || tm->tm_year > INT32_MAX - 1900 ||
        (unsigned int)tm->tm_mon >= 12 || tm->tm_mday < 1 ||
        tm->tm_mday > rtc_month_days(tm->tm_mon, tm->tm_year + 1900) ||
        (unsigned int)tm->tm_hour >= 24 || (unsigned int)tm->tm_min >= 60 ||
        (unsigned int)tm->tm_sec >= 60) return -EINVAL;
    return 0;
}
EXPORT_SYMBOL(rtc_valid_tm);

/* Gregorian day count relative to January 1, 1970. January of year 1
 * follows the leap day in year 0. Floor division also covers year 0. */
static s64 days_before_year(s64 year)
{
    s64 y = year - 1;
    s64 cycles = y < 0 ? (-y + 399) / 400 : 0;
    y += 400 * cycles;
    return y * 365 + y / 4 - y / 100 + y / 400 - 719162 - cycles * 146097;
}

time64_t mktime64(unsigned int year, unsigned int mon, unsigned int day,
                  unsigned int hour, unsigned int min, unsigned int sec)
{
    s64 days = days_before_year(year) + rtc_year_days(day, mon - 1, year);
    return ((days * 24 + hour) * 60 + min) * 60 + sec;
}
EXPORT_SYMBOL(mktime64);

time64_t rtc_tm_to_time64(struct rtc_time *tm)
{
    return mktime64(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
                    tm->tm_hour, tm->tm_min, tm->tm_sec);
}
EXPORT_SYMBOL(rtc_tm_to_time64);

void rtc_time64_to_tm(time64_t time, struct rtc_time *tm)
{
    s64 days = time / 86400;
    int rem = time % 86400;
    if (rem < 0) { rem += 86400; --days; }
    /* A 400-year estimate is within one year of the exact answer. */
    s64 year = 1970 + days * 400 / 146097;
    while (days_before_year(year) > days) --year;
    while (days_before_year(year + 1) <= days) ++year;
    int yday = days - days_before_year(year);
    *tm = (struct rtc_time){
        .tm_year = year - 1900, .tm_yday = yday + 1,
        .tm_wday = ((days + 4) % 7 + 7) % 7,
        .tm_hour = rem / 3600, .tm_min = rem / 60 % 60, .tm_sec = rem % 60,
    };
    unsigned int cycle_year = (year % 400 + 400) % 400;
    while (tm->tm_mon < 11) {
        int n = rtc_month_days(tm->tm_mon, cycle_year);
        if (yday < n) break;
        yday -= n;
        ++tm->tm_mon;
    }
    tm->tm_mday = yday + 1;
}
EXPORT_SYMBOL(rtc_time64_to_tm);

ktime_t rtc_tm_to_ktime(struct rtc_time tm)
{
    return ktime_set(rtc_tm_to_time64(&tm), 0);
}
EXPORT_SYMBOL_GPL(rtc_tm_to_ktime);

struct rtc_time rtc_ktime_to_tm(ktime_t kt)
{
    struct timespec64 ts = ns_to_timespec64(kt);
    struct rtc_time tm;
    rtc_time64_to_tm(ts.tv_sec + (ts.tv_nsec != 0), &tm);
    return tm;
}
EXPORT_SYMBOL_GPL(rtc_ktime_to_tm);
