/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/kstrtox.h>
#include <linux/string.h>
#include "power.h"

static ssize_t control_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%s\n", dev->power.runtime_auto ? "auto" : "on");
}

static ssize_t control_store(struct device *dev, struct device_attribute *attr,
                             const char *buf, size_t count)
{
    (void)attr;
    device_lock(dev);
    ssize_t ret = count;
    if (sysfs_streq(buf, "auto")) pm_runtime_allow(dev);
    else if (sysfs_streq(buf, "on")) pm_runtime_forbid(dev);
    else ret = -EINVAL;
    device_unlock(dev);
    return ret;
}
static DEVICE_ATTR_RW(control);

static ssize_t runtime_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    const char *status;
    if (dev->power.runtime_error) status = "error";
    else if (!pm_runtime_enabled(dev)) status = "unsupported";
    else switch (READ_ONCE(dev->power.runtime_status)) {
    case RPM_ACTIVE: status = "active"; break;
    case RPM_SUSPENDED: status = "suspended"; break;
    case RPM_SUSPENDING: status = "suspending"; break;
    case RPM_RESUMING: status = "resuming"; break;
    default: return -EIO;
    }
    return sysfs_emit(buf, "%s\n", status);
}
static DEVICE_ATTR_RO(runtime_status);

static ssize_t runtime_active_time_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%llu\n", (unsigned long long)(pm_runtime_active_time(dev) / NSEC_PER_MSEC));
}
static DEVICE_ATTR_RO(runtime_active_time);

static ssize_t runtime_suspended_time_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%llu\n", (unsigned long long)(pm_runtime_suspended_time(dev) / NSEC_PER_MSEC));
}
static DEVICE_ATTR_RO(runtime_suspended_time);

static ssize_t autosuspend_delay_ms_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    if (!dev->power.use_autosuspend) return -EIO;
    return sysfs_emit(buf, "%d\n", dev->power.autosuspend_delay);
}

static ssize_t autosuspend_delay_ms_store(struct device *dev, struct device_attribute *attr,
                                          const char *buf, size_t count)
{
    (void)attr;
    int delay;
    int ret = kstrtoint(buf, 0, &delay);
    if (ret) return ret;
    device_lock(dev);
    if (!dev->power.use_autosuspend) ret = -EIO;
    else pm_runtime_set_autosuspend_delay(dev, delay);
    device_unlock(dev);
    return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_RW(autosuspend_delay_ms);

static struct attribute *rpm_attrs[] = {
    &dev_attr_control.attr, &dev_attr_runtime_status.attr,
    &dev_attr_runtime_active_time.attr, &dev_attr_runtime_suspended_time.attr,
    &dev_attr_autosuspend_delay_ms.attr, NULL
};
static const struct attribute_group rpm_attr_group = { .name = "power", .attrs = rpm_attrs };

int dpm_sysfs_add(struct device *dev)
{
    if (dev->power.no_pm || dev->power.no_callbacks) return 0;
    return device_add_group(dev, &rpm_attr_group);
}

void dpm_sysfs_remove(struct device *dev)
{
    if (!dev->power.no_pm) device_remove_group(dev, &rpm_attr_group);
}
