/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include "rtc-core.h"

#define RTC_DEV_MAX 16
static dev_t rtc_devt;

static int rtc_dev_open(struct inode *inode, struct file *file)
{
    struct rtc_device *rtc = container_of(inode->i_cdev, struct rtc_device, char_dev);
    if (test_and_set_bit(RTC_DEV_BUSY, &rtc->flags)) return -EBUSY;
    file->private_data = rtc;
    unsigned long flags;
    spin_lock_irqsave(&rtc->irq_lock, flags);
    rtc->irq_data = 0;
    spin_unlock_irqrestore(&rtc->irq_lock, flags);
    return 0;
}

static int rtc_dev_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct rtc_device *rtc = file->private_data;
    rtc_irq_set_state(rtc, 0);
    rtc_update_irq_enable(rtc, 0);
    clear_bit(RTC_DEV_BUSY, &rtc->flags);
    return 0;
}

static ssize_t rtc_dev_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    struct rtc_device *rtc = file->private_data;
    if (count != sizeof(unsigned int) && count < sizeof(unsigned long)) return -EINVAL;
    for (;;) {
        unsigned long flags, data;
        spin_lock_irqsave(&rtc->irq_lock, flags);
        data = rtc->irq_data;
        rtc->irq_data = 0;
        spin_unlock_irqrestore(&rtc->irq_lock, flags);
        if (data) {
            if (count == sizeof(unsigned int))
                return put_user((unsigned int)data, (unsigned int __user *)buf) ? -EFAULT : 4;
            return put_user(data, (unsigned long __user *)buf) ? -EFAULT : (ssize_t)sizeof(data);
        }
        if (!rtc->ops) return -ENODEV;
        if (file->f_flags & O_NONBLOCK) return -EAGAIN;
        int rc = wait_event_interruptible(rtc->irq_queue, rtc->irq_data || !rtc->ops);
        if (rc) return rc;
    }
}

static __poll_t rtc_dev_poll(struct file *file, poll_table *wait)
{
    struct rtc_device *rtc = file->private_data;
    poll_wait(file, &rtc->irq_queue, wait);
    if (!rtc->ops) return POLLERR | POLLHUP;
    return __atomic_load_n(&rtc->irq_data, __ATOMIC_ACQUIRE) ? POLLIN | POLLRDNORM : 0;
}

static int rtc_param_ioctl(struct rtc_device *rtc, unsigned int cmd, void __user *arg)
{
    struct rtc_param param;
    if (copy_from_user(&param, arg, sizeof(param))) return -EFAULT;
    bool set = cmd == RTC_PARAM_SET;
    int rc = 0;
    switch (param.param) {
    case RTC_PARAM_FEATURES:
        if (set || param.index) return -EINVAL;
        param.uvalue = rtc->features[0];
        break;
    case RTC_PARAM_CORRECTION: {
        long offset;
        if (param.index) return -EINVAL;
        if (set) return rtc_set_offset(rtc, param.svalue);
        rc = rtc_read_offset(rtc, &offset);
        if (!rc) param.svalue = offset;
        break;
    }
    default:
        mutex_lock(&rtc->ops_lock);
        if (!rtc->ops) rc = -ENODEV;
        else if (set && rtc->ops->param_set) rc = rtc->ops->param_set(rtc->dev.parent, &param);
        else if (!set && rtc->ops->param_get) rc = rtc->ops->param_get(rtc->dev.parent, &param);
        else rc = -EINVAL;
        mutex_unlock(&rtc->ops_lock);
    }
    if (rc || set) return rc;
    return copy_to_user(arg, &param, sizeof(param)) ? -EFAULT : 0;
}

static long rtc_dev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct rtc_device *rtc = file->private_data;
    struct rtc_wkalrm alarm = {0};
    struct rtc_time tm;
    void __user *uarg = (void __user *)arg;
    int rc;
    if (!rtc->ops) return -ENODEV;
    if ((cmd == RTC_SET_TIME || cmd == RTC_EPOCH_SET || cmd == RTC_PARAM_SET) &&
        !capable(CAP_SYS_TIME)) return -EACCES;
    if (((cmd == RTC_IRQP_SET && arg > (unsigned int)rtc->max_user_freq) ||
         (cmd == RTC_PIE_ON && rtc->irq_freq > rtc->max_user_freq)) &&
        !capable(CAP_SYS_RESOURCE)) return -EACCES;
    switch (cmd) {
    case RTC_RD_TIME:
        rc = rtc_read_time(rtc, &tm);
        if (rc) return rc;
        return copy_to_user(uarg, &tm, sizeof(tm)) ? -EFAULT : 0;
    case RTC_SET_TIME:
        if (copy_from_user(&tm, uarg, sizeof(tm))) return -EFAULT;
        return rtc_set_time(rtc, &tm);
    case RTC_ALM_READ:
    case RTC_WKALM_RD:
        rc = rtc_read_alarm(rtc, &alarm);
        if (rc) return rc;
        if (cmd == RTC_ALM_READ) return copy_to_user(uarg, &alarm.time, sizeof(tm)) ? -EFAULT : 0;
        return copy_to_user(uarg, &alarm, sizeof(alarm)) ? -EFAULT : 0;
    case RTC_ALM_SET:
        if (copy_from_user(&alarm.time, uarg, sizeof(tm))) return -EFAULT;
        rc = rtc_read_time(rtc, &tm);
        if (rc) return rc;
        alarm.time.tm_year = tm.tm_year;
        alarm.time.tm_mon = tm.tm_mon;
        alarm.time.tm_mday = tm.tm_mday;
        if (rtc_valid_tm(&alarm.time)) return -EINVAL;
        if (rtc_tm_sub(&alarm.time, &tm) < 0)
            rtc_time64_to_tm(rtc_tm_to_time64(&alarm.time) + 86400, &alarm.time);
        return rtc_set_alarm(rtc, &alarm);
    case RTC_WKALM_SET:
        if (copy_from_user(&alarm, uarg, sizeof(alarm))) return -EFAULT;
        return rtc_set_alarm(rtc, &alarm);
    case RTC_AIE_OFF:
    case RTC_AIE_ON: return rtc_alarm_irq_enable(rtc, cmd == RTC_AIE_ON);
    case RTC_UIE_OFF:
    case RTC_UIE_ON: return rtc_update_irq_enable(rtc, cmd == RTC_UIE_ON);
    case RTC_PIE_OFF:
    case RTC_PIE_ON: return rtc_irq_set_state(rtc, cmd == RTC_PIE_ON);
    case RTC_IRQP_READ: return put_user((unsigned long)rtc->irq_freq, (unsigned long __user *)arg);
    case RTC_IRQP_SET: return rtc_irq_set_freq(rtc, arg);
    case RTC_PARAM_GET:
    case RTC_PARAM_SET: return rtc_param_ioctl(rtc, cmd, uarg);
    default:
        mutex_lock(&rtc->ops_lock);
        rc = !rtc->ops ? -ENODEV : !rtc->ops->ioctl ? -ENOTTY :
             rtc->ops->ioctl(rtc->dev.parent, cmd, arg);
        mutex_unlock(&rtc->ops_lock);
        return rc;
    }
}

static const struct file_operations rtc_dev_fops = {
    .owner = THIS_MODULE,
    .open = rtc_dev_open,
    .release = rtc_dev_release,
    .read = rtc_dev_read,
    .poll = rtc_dev_poll,
    .unlocked_ioctl = rtc_dev_ioctl,
};

int rtc_dev_init(void)
{
    return alloc_chrdev_region(&rtc_devt, 0, RTC_DEV_MAX, "rtc");
}

void rtc_dev_prepare(struct rtc_device *rtc)
{
    if (rtc->id >= RTC_DEV_MAX) {
        set_bit(RTC_NO_CDEV, &rtc->flags);
        return;
    }
    rtc->dev.devt = rtc_devt + rtc->id;
    cdev_init(&rtc->char_dev, &rtc_dev_fops);
    rtc->char_dev.owner = rtc->owner;
}
