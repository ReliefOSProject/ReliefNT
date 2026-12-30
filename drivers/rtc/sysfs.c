/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/kstrtox.h>
#include "rtc-core.h"

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%s %s\n", dev_driver_string(dev->parent), dev_name(dev->parent));
}
static DEVICE_ATTR_RO(name);

static ssize_t date_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct rtc_time tm;
    int rc = rtc_read_time(to_rtc_device(dev), &tm);
    if (rc) return rc;
    return sysfs_emit(buf, "%04d-%02d-%02d\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}
static DEVICE_ATTR_RO(date);

static ssize_t time_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct rtc_time tm;
    int rc = rtc_read_time(to_rtc_device(dev), &tm);
    if (rc) return rc;
    return sysfs_emit(buf, "%02d:%02d:%02d\n", tm.tm_hour, tm.tm_min, tm.tm_sec);
}
static DEVICE_ATTR_RO(time);

static ssize_t since_epoch_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct rtc_time tm;
    int rc = rtc_read_time(to_rtc_device(dev), &tm);
    if (rc) return rc;
    return sysfs_emit(buf, "%lld\n", (long long)rtc_tm_to_time64(&tm));
}
static DEVICE_ATTR_RO(since_epoch);

static ssize_t hctosys_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)dev;
    (void)attr;
    /* This architecture reads the persistent clock before RTC class init. */
    return sysfs_emit(buf, "0\n");
}
static DEVICE_ATTR_RO(hctosys);

static ssize_t max_user_freq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%d\n", to_rtc_device(dev)->max_user_freq);
}

static ssize_t max_user_freq_store(struct device *dev, struct device_attribute *attr,
                                   const char *buf, size_t count)
{
    (void)attr;
    unsigned long value;
    int rc = kstrtoul(buf, 0, &value);
    if (rc) return rc;
    if (!value || value >= 4096) return -EINVAL;
    to_rtc_device(dev)->max_user_freq = value;
    return count;
}
static DEVICE_ATTR_RW(max_user_freq);

static ssize_t wakealarm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct rtc_wkalrm alarm;
    int rc = rtc_read_alarm(to_rtc_device(dev), &alarm);
    if (rc || !alarm.enabled) return rc;
    return sysfs_emit(buf, "%lld\n", (long long)rtc_tm_to_time64(&alarm.time));
}

static ssize_t wakealarm_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count)
{
    (void)attr;
    struct rtc_device *rtc = to_rtc_device(dev);
    struct rtc_time tm;
    struct rtc_wkalrm alarm = {0};
    int rc = rtc_read_time(rtc, &tm);
    if (rc) return rc;
    time64_t now = rtc_tm_to_time64(&tm), value;
    bool relative = *buf == '+', push = relative && buf[1] == '=';
    rc = kstrtos64(buf + (push ? 2 : relative), 0, &value);
    if (rc) return rc;
    if (relative && !push && __builtin_add_overflow(value, now, &value)) return -ERANGE;
    if (push || value > now) {
        rc = rtc_read_alarm(rtc, &alarm);
        if (rc) return rc;
        if (push && !alarm.enabled) return -EINVAL;
        if (alarm.enabled && !push) return -EBUSY;
        if (push && __builtin_add_overflow(value, rtc_tm_to_time64(&alarm.time), &value))
            return -ERANGE;
        alarm.enabled = 1;
    } else {
        value = now + 300;
    }
    if (value < 0 || value > RTC_TIMESTAMP_END_9999) return -ERANGE;
    rtc_time64_to_tm(value, &alarm.time);
    rc = rtc_set_alarm(rtc, &alarm);
    return rc ? rc : (ssize_t)count;
}
static DEVICE_ATTR_RW(wakealarm);

static ssize_t offset_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    long offset;
    int rc = rtc_read_offset(to_rtc_device(dev), &offset);
    return rc ? rc : sysfs_emit(buf, "%ld\n", offset);
}

static ssize_t offset_store(struct device *dev, struct device_attribute *attr,
                            const char *buf, size_t count)
{
    (void)attr;
    long value;
    int rc = kstrtol(buf, 10, &value);
    if (!rc) rc = rtc_set_offset(to_rtc_device(dev), value);
    return rc ? rc : (ssize_t)count;
}
static DEVICE_ATTR_RW(offset);

static ssize_t range_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct rtc_device *rtc = to_rtc_device(dev);
    return sysfs_emit(buf, "[%lld,%llu]\n", (long long)rtc->range_min,
                      (unsigned long long)rtc->range_max);
}
static DEVICE_ATTR_RO(range);

static umode_t rtc_attr_is_visible(struct kobject *kobj, struct attribute *attr, int index)
{
    (void)index;
    struct rtc_device *rtc = to_rtc_device(kobj_to_dev(kobj));
    if (attr == &dev_attr_wakealarm.attr && !test_bit(RTC_FEATURE_ALARM, rtc->features)) return 0;
    if (attr == &dev_attr_offset.attr && (!rtc->ops || !rtc->ops->set_offset)) return 0;
    if (attr == &dev_attr_range.attr && (time64_t)rtc->range_max == rtc->range_min) return 0;
    return attr->mode;
}

static struct attribute *rtc_attrs[] = {
    &dev_attr_name.attr, &dev_attr_date.attr, &dev_attr_time.attr, &dev_attr_since_epoch.attr,
    &dev_attr_max_user_freq.attr, &dev_attr_hctosys.attr, &dev_attr_wakealarm.attr,
    &dev_attr_offset.attr, &dev_attr_range.attr, NULL,
};
static const struct attribute_group rtc_group = {
    .attrs = rtc_attrs, .is_visible = rtc_attr_is_visible,
};
static const struct attribute_group *rtc_groups[] = { &rtc_group, NULL };

const struct attribute_group **rtc_get_dev_attribute_groups(void)
{
    return rtc_groups;
}
