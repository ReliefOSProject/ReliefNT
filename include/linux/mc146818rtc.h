/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _MC146818RTC_H
#define _MC146818RTC_H
#include <asm/mc146818rtc.h>
#include <linux/rtc.h>
extern spinlock_t rtc_lock;
#define RTC_SECONDS 0
#define RTC_SECONDS_ALARM 1
#define RTC_MINUTES 2
#define RTC_MINUTES_ALARM 3
#define RTC_HOURS 4
#define RTC_HOURS_ALARM 5
#define RTC_DAY_OF_WEEK 6
#define RTC_DAY_OF_MONTH 7
#define RTC_MONTH 8
#define RTC_YEAR 9
#define RTC_REG_A 10
#define RTC_REG_B 11
#define RTC_REG_C 12
#define RTC_REG_D 13
#define RTC_FREQ_SELECT RTC_REG_A
#define RTC_UIP 0x80
#define RTC_DIV_RESET2 0x70
#define RTC_RATE_SELECT 0x0f
#define RTC_CONTROL RTC_REG_B
#define RTC_SET 0x80
#define RTC_PIE 0x40
#define RTC_AIE 0x20
#define RTC_UIE 0x10
#define RTC_SQWE 0x08
#define RTC_DM_BINARY 0x04
#define RTC_24H 0x02
#define RTC_DST_EN 0x01
#define RTC_INTR_FLAGS RTC_REG_C
#define RTC_VALID RTC_REG_D
#define RTC_VRT 0x80
#define RTC_ALARM_DONT_CARE 0xc0

bool mc146818_does_rtc_work(void);
bool mc146818_avoid_UIP(void (*callback)(unsigned char, void *), int timeout, void *param);
int mc146818_get_time(struct rtc_time *time, int timeout);
int mc146818_set_time(struct rtc_time *time);
#endif
