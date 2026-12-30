/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/bcd.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/mc146818rtc.h>

/* An update can start and finish while the CPU is servicing an SMI. Check
 * both UIP and the seconds register either side of the entire transaction. */
bool mc146818_avoid_UIP(void (*callback)(unsigned char, void *), int timeout, void *param)
{
    for (int ms = 0; ms < timeout; ++ms) {
        for (int attempt = 0; attempt < 10; ++attempt) {
            unsigned long flags;
            spin_lock_irqsave(&rtc_lock, flags);
            unsigned char sec = CMOS_READ(RTC_SECONDS);
            bool ready = !(CMOS_READ(RTC_REG_A) & RTC_UIP) && CMOS_READ(RTC_SECONDS) == sec;
            if (ready) {
                if (callback) callback(sec, param);
                ready = !(CMOS_READ(RTC_REG_A) & RTC_UIP) && CMOS_READ(RTC_SECONDS) == sec;
            }
            spin_unlock_irqrestore(&rtc_lock, flags);
            if (ready) return true;
            udelay(100);
        }
    }
    return false;
}
EXPORT_SYMBOL_GPL(mc146818_avoid_UIP);

bool mc146818_does_rtc_work(void)
{
    return mc146818_avoid_UIP(NULL, 1000, NULL);
}
EXPORT_SYMBOL_GPL(mc146818_does_rtc_work);

static int rtc_decode(u8 reg, bool bcd)
{
    return bcd ? (int)bcd2bin(reg) : reg;
}

static void read_calendar(unsigned char sec, void *data)
{
    struct rtc_time *tm = data;
    u8 ctrl = CMOS_READ(RTC_CONTROL);
    bool bcd = RTC_ALWAYS_BCD || !(ctrl & RTC_DM_BINARY);
    u8 hours = CMOS_READ(RTC_HOURS);
    tm->tm_sec = rtc_decode(sec, bcd);
    tm->tm_min = rtc_decode(CMOS_READ(RTC_MINUTES), bcd);
    tm->tm_hour = rtc_decode(hours & 0x7f, bcd);
    if (!(ctrl & RTC_24H))
        tm->tm_hour = tm->tm_hour % 12 + ((hours & 0x80) ? 12 : 0);
    tm->tm_mday = rtc_decode(CMOS_READ(RTC_DAY_OF_MONTH), bcd);
    tm->tm_mon = rtc_decode(CMOS_READ(RTC_MONTH), bcd) - 1;
    tm->tm_year = rtc_decode(CMOS_READ(RTC_YEAR), bcd);
    if (tm->tm_year < 70) tm->tm_year += 100;
}

int mc146818_get_time(struct rtc_time *tm, int timeout)
{
    *tm = (struct rtc_time){0};
    if (!mc146818_avoid_UIP(read_calendar, timeout, tm)) {
        *tm = (struct rtc_time){0};
        return -ETIMEDOUT;
    }
    if (!rtc_valid_tm(tm))
        rtc_time64_to_tm(rtc_tm_to_time64(tm), tm);
    return 0;
}
EXPORT_SYMBOL_GPL(mc146818_get_time);

int mc146818_set_time(struct rtc_time *tm)
{
    if (rtc_valid_tm(tm) || tm->tm_year >= 170) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&rtc_lock, flags);
    u8 ctrl = CMOS_READ(RTC_CONTROL);
    u8 freq = CMOS_READ(RTC_FREQ_SELECT);
    bool bcd = RTC_ALWAYS_BCD || !(ctrl & RTC_DM_BINARY);
    u8 hour = tm->tm_hour;
    if (!(ctrl & RTC_24H)) hour = hour % 12 ? hour % 12 : 12;
    if (bcd) hour = bin2bcd(hour);
    if (!(ctrl & RTC_24H) && tm->tm_hour >= 12) hour |= 0x80;

    CMOS_WRITE(ctrl | RTC_SET, RTC_CONTROL);
    CMOS_WRITE(freq | RTC_DIV_RESET2, RTC_FREQ_SELECT);
    CMOS_WRITE(bcd ? bin2bcd(tm->tm_year % 100) : tm->tm_year % 100, RTC_YEAR);
    CMOS_WRITE(bcd ? bin2bcd(tm->tm_mon + 1) : tm->tm_mon + 1, RTC_MONTH);
    CMOS_WRITE(bcd ? bin2bcd(tm->tm_mday) : tm->tm_mday, RTC_DAY_OF_MONTH);
    CMOS_WRITE(hour, RTC_HOURS);
    CMOS_WRITE(bcd ? bin2bcd(tm->tm_min) : tm->tm_min, RTC_MINUTES);
    CMOS_WRITE(bcd ? bin2bcd(tm->tm_sec) : tm->tm_sec, RTC_SECONDS);
    CMOS_WRITE(ctrl, RTC_CONTROL);
    CMOS_WRITE(freq, RTC_FREQ_SELECT);
    spin_unlock_irqrestore(&rtc_lock, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(mc146818_set_time);
