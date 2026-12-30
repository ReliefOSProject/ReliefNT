/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_MC146818RTC_H
#define _ASM_X86_MC146818RTC_H
#define RTC_PORT(x) (0x70 + (x))
#define RTC_ALWAYS_BCD 1
#define RTC_IRQ 8
unsigned char rtc_cmos_read(unsigned char addr);
void rtc_cmos_write(unsigned char val, unsigned char addr);
#define CMOS_READ(reg) rtc_cmos_read(reg)
#define CMOS_WRITE(val, reg) rtc_cmos_write((val), (reg))
#endif
