/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PM_WAKEUP_H
#define _LINUX_PM_WAKEUP_H
#include <linux/device.h>
#include <linux/errno.h>

static inline bool device_can_wakeup(struct device *dev)
{
    return dev && dev->power.can_wakeup;
}
static inline bool device_may_wakeup(struct device *dev)
{
    return device_can_wakeup(dev) && dev->power.should_wakeup;
}
static inline void device_set_wakeup_capable(struct device *dev, bool capable)
{
    dev->power.can_wakeup = capable;
}
static inline int device_set_wakeup_enable(struct device *dev, bool enable)
{
    if (!device_can_wakeup(dev)) return -EINVAL;
    dev->power.should_wakeup = enable;
    return 0;
}
static inline int device_wakeup_enable(struct device *dev) { return device_set_wakeup_enable(dev, true); }
static inline int device_wakeup_disable(struct device *dev) { return device_set_wakeup_enable(dev, false); }
static inline int device_init_wakeup(struct device *dev, bool enable)
{
    if (enable) {
        device_set_wakeup_capable(dev, true);
        return device_wakeup_enable(dev);
    }
    device_wakeup_disable(dev);
    device_set_wakeup_capable(dev, false);
    return 0;
}
#endif
