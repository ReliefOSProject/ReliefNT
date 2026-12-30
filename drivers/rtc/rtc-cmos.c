/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/bcd.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/mc146818rtc.h>
#include <linux/platform_device.h>

struct cmos_rtc {
    struct rtc_device *rtc;
    int irq;
};

static int cmos_read_time(struct device *dev, struct rtc_time *tm)
{
    (void)dev;
    return mc146818_get_time(tm, 1000);
}

static int cmos_set_time(struct device *dev, struct rtc_time *tm)
{
    (void)dev;
    return mc146818_set_time(tm);
}

static int cmos_alarm_irq_enable(struct device *dev, unsigned int enabled)
{
    struct cmos_rtc *cmos = dev_get_drvdata(dev);
    if (cmos->irq < 0) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&rtc_lock, flags);
    u8 ctrl = CMOS_READ(RTC_CONTROL);
    CMOS_WRITE(enabled ? ctrl | RTC_AIE : ctrl & ~RTC_AIE, RTC_CONTROL);
    spin_unlock_irqrestore(&rtc_lock, flags);
    return 0;
}

static void read_alarm_regs(unsigned char seconds, void *ptr)
{
    (void)seconds;
    struct rtc_wkalrm *alarm = ptr;
    u8 ctrl = CMOS_READ(RTC_CONTROL);
    bool bcd = RTC_ALWAYS_BCD || !(ctrl & RTC_DM_BINARY);
    u8 hour = CMOS_READ(RTC_HOURS_ALARM);
    u8 min = CMOS_READ(RTC_MINUTES_ALARM);
    u8 sec = CMOS_READ(RTC_SECONDS_ALARM);
    alarm->enabled = !!(ctrl & RTC_AIE);
    alarm->time.tm_sec = bcd ? bcd2bin(sec) : sec;
    alarm->time.tm_min = bcd ? bcd2bin(min) : min;
    alarm->time.tm_hour = bcd ? bcd2bin(hour & 0x7f) : hour & 0x7f;
    if (!(ctrl & RTC_24H))
        alarm->time.tm_hour = alarm->time.tm_hour % 12 + ((hour & 0x80) ? 12 : 0);
}

static int cmos_read_alarm(struct device *dev, struct rtc_wkalrm *alarm)
{
    struct cmos_rtc *cmos = dev_get_drvdata(dev);
    if (cmos->irq < 0) return -EINVAL;
    struct rtc_time now;
    int rc = cmos_read_time(dev, &now);
    if (rc) return rc;
    alarm->time = now;
    alarm->pending = 0;
    if (!mc146818_avoid_UIP(read_alarm_regs, 10, alarm)) return -ETIMEDOUT;
    if (rtc_valid_tm(&alarm->time)) return -EINVAL;
    if (rtc_tm_sub(&alarm->time, &now) < 0)
        rtc_time64_to_tm(rtc_tm_to_time64(&alarm->time) + 86400, &alarm->time);
    return 0;
}

static void write_alarm_regs(unsigned char seconds, void *ptr)
{
    (void)seconds;
    struct rtc_wkalrm *alarm = ptr;
    struct rtc_time *tm = &alarm->time;
    u8 ctrl = CMOS_READ(RTC_CONTROL) & ~RTC_AIE;
    bool bcd = RTC_ALWAYS_BCD || !(ctrl & RTC_DM_BINARY);
    u8 hour = tm->tm_hour;
    if (!(ctrl & RTC_24H)) hour = hour % 12 ? hour % 12 : 12;
    if (bcd) hour = bin2bcd(hour);
    if (!(ctrl & RTC_24H) && tm->tm_hour >= 12) hour |= 0x80;
    CMOS_WRITE(ctrl, RTC_CONTROL);
    CMOS_WRITE(hour, RTC_HOURS_ALARM);
    CMOS_WRITE(bcd ? bin2bcd(tm->tm_min) : tm->tm_min, RTC_MINUTES_ALARM);
    CMOS_WRITE(bcd ? bin2bcd(tm->tm_sec) : tm->tm_sec, RTC_SECONDS_ALARM);
    (void)CMOS_READ(RTC_INTR_FLAGS);
    if (alarm->enabled) CMOS_WRITE(ctrl | RTC_AIE, RTC_CONTROL);
}

static int cmos_set_alarm(struct device *dev, struct rtc_wkalrm *alarm)
{
    struct cmos_rtc *cmos = dev_get_drvdata(dev);
    if (cmos->irq < 0) return -EINVAL;
    struct rtc_time now;
    int rc = cmos_read_time(dev, &now);
    if (rc) return rc;
    time64_t delta = rtc_tm_sub(&alarm->time, &now);
    if (delta <= 0) return -ETIME;
    if ((u64)delta > cmos->rtc->alarm_offset_max) return -EINVAL;
    if (!mc146818_avoid_UIP(write_alarm_regs, 10, alarm)) return -ETIMEDOUT;
    /* If the second rolled during programming, the daily comparator has
     * already missed this occurrence. Let the RTC core deliver it now. */
    rc = cmos_read_time(dev, &now);
    if (!rc && rtc_tm_sub(&alarm->time, &now) <= 0) return -ETIME;
    return rc;
}

static const struct rtc_class_ops cmos_rtc_ops = {
    .read_time = cmos_read_time,
    .set_time = cmos_set_time,
    .read_alarm = cmos_read_alarm,
    .set_alarm = cmos_set_alarm,
    .alarm_irq_enable = cmos_alarm_irq_enable,
};

static irqreturn_t cmos_interrupt(int irq, void *data)
{
    (void)irq;
    struct cmos_rtc *cmos = data;
    unsigned long flags;
    spin_lock_irqsave(&rtc_lock, flags);
    u8 status = CMOS_READ(RTC_INTR_FLAGS);
    u8 ctrl = CMOS_READ(RTC_CONTROL);
    status &= RTC_IRQF | (ctrl & (RTC_PIE | RTC_AIE | RTC_UIE));
    if (status & RTC_AF) CMOS_WRITE(ctrl & ~RTC_AIE, RTC_CONTROL);
    spin_unlock_irqrestore(&rtc_lock, flags);
    if (!(status & RTC_IRQF) || !(status & (RTC_AF | RTC_PF | RTC_UF))) return IRQ_NONE;
    rtc_update_irq(cmos->rtc, 1, status);
    return IRQ_HANDLED;
}

static int cmos_platform_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    struct resource *ports = platform_get_resource(pdev, IORESOURCE_IO, 0);
    if (!ports || ports->start != RTC_PORT(0) || resource_size(ports) < 2) return -ENODEV;
    if (!devm_request_region(dev, ports->start, resource_size(ports), "rtc_cmos")) return -EBUSY;
    if (!mc146818_does_rtc_work()) return -ENODEV;
    struct cmos_rtc *cmos = devm_kzalloc(dev, sizeof(*cmos), GFP_KERNEL);
    if (!cmos) return -ENOMEM;
    platform_set_drvdata(pdev, cmos);
    struct rtc_device *rtc = devm_rtc_allocate_device(dev);
    if (IS_ERR(rtc)) return PTR_ERR(rtc);
    cmos->rtc = rtc;
    cmos->irq = platform_get_irq_optional(pdev, 0);
    rtc->ops = &cmos_rtc_ops;
    rtc->range_max = 3155759999ULL; /* 2069-12-31 23:59:59 UTC */
    rtc->alarm_offset_max = 86400 - 1;
    unsigned long flags;
    spin_lock_irqsave(&rtc_lock, flags);
    u8 ctrl = CMOS_READ(RTC_CONTROL);
    CMOS_WRITE(ctrl & ~(RTC_PIE | RTC_AIE | RTC_UIE), RTC_CONTROL);
    (void)CMOS_READ(RTC_INTR_FLAGS);
    spin_unlock_irqrestore(&rtc_lock, flags);
    if (cmos->irq < 0) {
        clear_bit(RTC_FEATURE_ALARM, rtc->features);
        clear_bit(RTC_FEATURE_UPDATE_INTERRUPT, rtc->features);
    } else {
        int rc = devm_request_irq(dev, cmos->irq, cmos_interrupt, 0, "rtc_cmos", cmos);
        if (rc) return rc;
    }
    return devm_rtc_register_device(rtc);
}

static void cmos_platform_remove(struct platform_device *pdev)
{
    (void)cmos_alarm_irq_enable(&pdev->dev, 0);
}

static struct platform_driver cmos_platform_driver = {
    .driver = { .name = "rtc_cmos" },
    .probe = cmos_platform_probe,
    .remove = cmos_platform_remove,
};
module_platform_driver(cmos_platform_driver);
