/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mc146818rtc.h>
#include <linux/platform_device.h>

DEFINE_SPINLOCK(rtc_lock);
EXPORT_SYMBOL(rtc_lock);

/* Register selection and data access are serialized by rtc_lock. Use the
 * seven-bit index so a transaction cannot leave the NMI mask asserted. */
unsigned char rtc_cmos_read(unsigned char addr)
{
    outb(addr & 0x7f, RTC_PORT(0));
    outb(0, 0x80);
    return inb(RTC_PORT(1));
}
EXPORT_SYMBOL(rtc_cmos_read);

void rtc_cmos_write(unsigned char val, unsigned char addr)
{
    outb(addr & 0x7f, RTC_PORT(0));
    outb(0, 0x80);
    outb(val, RTC_PORT(1));
}
EXPORT_SYMBOL(rtc_cmos_write);

void read_persistent_clock64(struct timespec64 *ts)
{
    struct rtc_time tm;
    *ts = (struct timespec64){0};
    if (!mc146818_get_time(&tm, 1000) && !rtc_valid_tm(&tm))
        ts->tv_sec = rtc_tm_to_time64(&tm);
}

#ifdef CONFIG_RTC_DRV_CMOS
static int __init add_rtc_cmos(void)
{
    static const struct resource resources[] = {
        DEFINE_RES_IO(RTC_PORT(0), 2),
        DEFINE_RES_IRQ(RTC_IRQ),
    };
    struct platform_device *pdev = platform_device_register_simple("rtc_cmos",
                    PLATFORM_DEVID_NONE, resources, 2);
    return PTR_ERR_OR_ZERO(pdev);
}
device_initcall(add_rtc_cmos);
#endif
