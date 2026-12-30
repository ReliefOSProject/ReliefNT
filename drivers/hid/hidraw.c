/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/cdev.h>
#include <linux/compiler.h>
#include <linux/hidraw.h>
#include <linux/idr.h>
#include <linux/poll.h>
#include <linux/string.h>
#include <linux/uaccess.h>

struct hidraw {
    unsigned int minor;
    int exist, open;
    wait_queue_head_t wait;
    struct hid_device *hid;
    struct device dev;
    struct cdev cdev;
    struct mutex mutex;
    spinlock_t list_lock;
    struct list_head list;
};

struct hidraw_report {
    u8 *value;
    size_t len;
};

struct hidraw_list {
    struct hidraw_report buffer[HIDRAW_BUFFER_SIZE];
    unsigned int head, tail;
    struct hidraw *hidraw;
    struct list_head node;
    struct mutex read_mutex;
    bool revoked;
};

static DEFINE_IDA(hidraw_ida);
static dev_t hidraw_devt;
static const struct class hidraw_class = { .name = "hidraw" };

static int hidraw_open(struct inode *inode, struct file *file)
{
    struct hidraw *raw = container_of(inode->i_cdev, struct hidraw, cdev);
    struct hidraw_list *client = kzalloc(sizeof(*client), GFP_KERNEL);
    if (!client)
        return -ENOMEM;
    int ret = mutex_lock_interruptible(&raw->mutex);
    if (ret)
        goto free;
    if (!raw->exist) {
        ret = -ENODEV;
        goto unlock;
    }
    if (!raw->open) {
        ret = hid_hw_open(raw->hid);
        if (ret)
            goto unlock;
    }
    raw->open++;
    get_device(&raw->dev);
    client->hidraw = raw;
    mutex_init(&client->read_mutex);
    file->private_data = client;
    unsigned long flags;
    spin_lock_irqsave(&raw->list_lock, flags);
    list_add_tail(&client->node, &raw->list);
    spin_unlock_irqrestore(&raw->list_lock, flags);
    mutex_unlock(&raw->mutex);
    return nonseekable_open(inode, file);
unlock:
    mutex_unlock(&raw->mutex);
free:
    kfree(client);
    return ret;
}

static int hidraw_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct hidraw_list *client = file->private_data;
    struct hidraw *raw = client->hidraw;
    unsigned long flags;
    mutex_lock(&raw->mutex);
    spin_lock_irqsave(&raw->list_lock, flags);
    list_del(&client->node);
    spin_unlock_irqrestore(&raw->list_lock, flags);
    if (!--raw->open && raw->exist)
        hid_hw_close(raw->hid);
    mutex_unlock(&raw->mutex);
    while (client->tail != client->head) {
        kfree(client->buffer[client->tail].value);
        client->tail = (client->tail + 1) % HIDRAW_BUFFER_SIZE;
    }
    kfree(client);
    put_device(&raw->dev);
    return 0;
}

int hidraw_report_event(struct hid_device *hid, u8 *data, int len)
{
    struct hidraw *raw = hid->hidraw;
    struct hidraw_list *client;
    unsigned long flags;
    int ret = 0;
    if (!raw || len <= 0)
        return -EINVAL;
    spin_lock_irqsave(&raw->list_lock, flags);
    list_for_each_entry(client, &raw->list, node) {
        unsigned int next = (client->head + 1) % HIDRAW_BUFFER_SIZE;
        if (next == client->tail || client->revoked)
            continue;
        u8 *copy = kmemdup(data, len, GFP_ATOMIC);
        if (!copy) {
            ret = -ENOMEM;
            break;
        }
        client->buffer[client->head] = (struct hidraw_report){ .value = copy, .len = len };
        WRITE_ONCE(client->head, next);
    }
    spin_unlock_irqrestore(&raw->list_lock, flags);
    wake_up_interruptible(&raw->wait);
    return ret;
}
EXPORT_SYMBOL_GPL(hidraw_report_event);

static bool hidraw_pending(struct hidraw_list *client)
{
    return READ_ONCE(client->head) != READ_ONCE(client->tail);
}

static bool hidraw_dead(struct hidraw_list *client)
{
    return !READ_ONCE(client->hidraw->exist) || READ_ONCE(client->revoked);
}

static ssize_t hidraw_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
    (void)ppos;
    struct hidraw_list *client = file->private_data;
    struct hidraw *raw = client->hidraw;
    unsigned long flags;
    for (;;) {
        int ret = mutex_lock_interruptible(&client->read_mutex);
        if (ret)
            return ret;
        spin_lock_irqsave(&raw->list_lock, flags);
        if (client->revoked) {
            ret = -ENODEV;
        } else if (hidraw_pending(client)) {
            struct hidraw_report report = client->buffer[client->tail];
            WRITE_ONCE(client->tail, (client->tail + 1) % HIDRAW_BUFFER_SIZE);
            spin_unlock_irqrestore(&raw->list_lock, flags);
            if (count > report.len)
                count = report.len;
            ret = copy_to_user(buf, report.value, count) ? -EFAULT : (int)count;
            kfree(report.value);
            mutex_unlock(&client->read_mutex);
            return ret;
        } else if (!READ_ONCE(raw->exist)) {
            ret = -EIO;
        } else if (file->f_flags & O_NONBLOCK) {
            ret = -EAGAIN;
        }
        spin_unlock_irqrestore(&raw->list_lock, flags);
        mutex_unlock(&client->read_mutex);
        if (ret)
            return ret;
        ret = wait_event_interruptible(raw->wait, hidraw_pending(client) || hidraw_dead(client));
        if (ret)
            return ret;
    }
}

static __poll_t hidraw_poll(struct file *file, poll_table *wait)
{
    struct hidraw_list *client = file->private_data;
    __poll_t mask = POLLOUT | POLLWRNORM;
    poll_wait(file, &client->hidraw->wait, wait);
    if (hidraw_pending(client))
        mask |= POLLIN | POLLRDNORM;
    if (hidraw_dead(client))
        mask |= POLLERR | POLLHUP;
    return mask;
}

static int hidraw_send_report(struct hid_device *hid, const void __user *buf, size_t count, u8 type)
{
    if (count < 2 || count > HID_MAX_BUFFER_SIZE)
        return -EINVAL;
    u8 *report = kmalloc(count, GFP_KERNEL);
    if (!report)
        return -ENOMEM;
    int ret = -EFAULT;
    if (!copy_from_user(report, buf, count)) {
        ret = -ENOSYS;
        if (type == HID_OUTPUT_REPORT && !(hid->quirks & HID_QUIRK_NO_OUTPUT_REPORTS_ON_INTR_EP))
            ret = hid_hw_output_report(hid, report, count);
        if (ret == -ENOSYS)
            ret = hid_hw_raw_request(hid, report[0], report, count, type, HID_REQ_SET_REPORT);
    }
    kfree(report);
    return ret;
}

static int hidraw_get_report(struct hid_device *hid, void __user *buf, size_t count, u8 type)
{
    if (count < 2 || count > HID_MAX_BUFFER_SIZE)
        return -EINVAL;
    u8 *report = kzalloc(count, GFP_KERNEL);
    if (!report)
        return -ENOMEM;
    int ret = -EFAULT;
    if (!get_user(report[0], (u8 __user *)buf)) {
        ret = hid_hw_raw_request(hid, report[0], report, count, type, HID_REQ_GET_REPORT);
        if (ret > (int)count)
            ret = count;
        if (ret > 0 && copy_to_user(buf, report, ret))
            ret = -EFAULT;
    }
    kfree(report);
    return ret;
}

static ssize_t hidraw_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
    (void)ppos;
    struct hidraw_list *client = file->private_data;
    struct hidraw *raw = client->hidraw;
    int ret = mutex_lock_interruptible(&raw->mutex);
    if (ret)
        return ret;
    ret = hidraw_dead(client) ? -ENODEV : hidraw_send_report(raw->hid, buf, count, HID_OUTPUT_REPORT);
    mutex_unlock(&raw->mutex);
    return ret;
}

static long hidraw_ioctl_locked(struct hidraw_list *client, unsigned int cmd, void __user *user)
{
    struct hidraw *raw = client->hidraw;
    struct hid_device *hid = raw->hid;
    const char *str;
    unsigned int len = _IOC_SIZE(cmd);
    if (hidraw_dead(client))
        return -ENODEV;
    switch (cmd) {
    case HIDIOCGRDESCSIZE:
        return put_user(hid->rsize, (int __user *)user);
    case HIDIOCGRDESC: {
        struct hidraw_report_descriptor __user *desc = user;
        if (get_user(len, &desc->size))
            return -EFAULT;
        if (len >= HID_MAX_DESCRIPTOR_SIZE)
            return -EINVAL;
        if (len > hid->rsize)
            len = hid->rsize;
        return copy_to_user(desc->value, hid->rdesc, len) ? -EFAULT : 0;
    }
    case HIDIOCGRAWINFO: {
        struct hidraw_devinfo info = { hid->bus, hid->vendor, hid->product };
        return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
    }
    case HIDIOCREVOKE: {
        unsigned long flags;
        if (user)
            return -EINVAL;
        spin_lock_irqsave(&raw->list_lock, flags);
        WRITE_ONCE(client->revoked, true);
        spin_unlock_irqrestore(&raw->list_lock, flags);
        wake_up_interruptible(&raw->wait);
        return 0;
    }
    }
    if (_IOC_TYPE(cmd) != 'H')
        return -EINVAL;
    switch (_IOC_NR(cmd)) {
    case _IOC_NR(HIDIOCGRAWNAME(0)): str = hid->name; break;
    case _IOC_NR(HIDIOCGRAWPHYS(0)): str = hid->phys; break;
    case _IOC_NR(HIDIOCGRAWUNIQ(0)): str = hid->uniq; break;
    case _IOC_NR(HIDIOCSFEATURE(0)): return hidraw_send_report(hid, user, len, HID_FEATURE_REPORT);
    case _IOC_NR(HIDIOCGFEATURE(0)): return hidraw_get_report(hid, user, len, HID_FEATURE_REPORT);
    case _IOC_NR(HIDIOCSINPUT(0)): return hidraw_send_report(hid, user, len, HID_INPUT_REPORT);
    case _IOC_NR(HIDIOCGINPUT(0)): return hidraw_get_report(hid, user, len, HID_INPUT_REPORT);
    case _IOC_NR(HIDIOCSOUTPUT(0)): return hidraw_send_report(hid, user, len, HID_OUTPUT_REPORT);
    case _IOC_NR(HIDIOCGOUTPUT(0)): return hidraw_get_report(hid, user, len, HID_OUTPUT_REPORT);
    default: return -ENOTTY;
    }
    if (_IOC_DIR(cmd) != _IOC_READ)
        return -EINVAL;
    if (len > strlen(str) + 1)
        len = strlen(str) + 1;
    return copy_to_user(user, str, len) ? -EFAULT : (long)len;
}

static long hidraw_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct hidraw_list *client = file->private_data;
    struct hidraw *raw = client->hidraw;
    long ret = mutex_lock_interruptible(&raw->mutex);
    if (ret)
        return ret;
    ret = hidraw_ioctl_locked(client, cmd, (void __user *)arg);
    mutex_unlock(&raw->mutex);
    return ret;
}

static const struct file_operations hidraw_ops = {
    .owner = THIS_MODULE, .open = hidraw_open, .release = hidraw_release,
    .read = hidraw_read, .write = hidraw_write, .poll = hidraw_poll,
    .unlocked_ioctl = hidraw_ioctl,
};

static void hidraw_free(struct device *dev)
{
    struct hidraw *raw = container_of(dev, struct hidraw, dev);
    ida_free(&hidraw_ida, raw->minor);
    kfree(raw);
}

int hidraw_connect(struct hid_device *hid)
{
    struct hidraw *raw = kzalloc(sizeof(*raw), GFP_KERNEL);
    if (!raw)
        return -ENOMEM;
    int minor = ida_alloc_max(&hidraw_ida, HIDRAW_MAX_DEVICES - 1, GFP_KERNEL);
    if (minor < 0) {
        kfree(raw);
        return minor;
    }
    raw->hid = hid;
    raw->minor = minor;
    raw->exist = 1;
    init_waitqueue_head(&raw->wait);
    mutex_init(&raw->mutex);
    spin_lock_init(&raw->list_lock);
    INIT_LIST_HEAD(&raw->list);
    device_initialize(&raw->dev);
    raw->dev.class = &hidraw_class;
    raw->dev.parent = &hid->dev;
    raw->dev.devt = hidraw_devt + minor;
    raw->dev.release = hidraw_free;
    int ret = dev_set_name(&raw->dev, "hidraw%d", minor);
    if (!ret) {
        cdev_init(&raw->cdev, &hidraw_ops);
        raw->cdev.owner = THIS_MODULE;
        ret = cdev_device_add(&raw->cdev, &raw->dev);
    }
    if (ret) {
        put_device(&raw->dev);
        return ret;
    }
    hid->hidraw = raw;
    return 0;
}

void hidraw_disconnect(struct hid_device *hid)
{
    struct hidraw *raw = hid->hidraw;
    if (!raw)
        return;
    hid->hidraw = NULL;
    mutex_lock(&raw->mutex);
    WRITE_ONCE(raw->exist, 0);
    if (raw->open)
        hid_hw_close(hid);
    raw->hid = NULL;
    mutex_unlock(&raw->mutex);
    wake_up_interruptible(&raw->wait);
    cdev_device_del(&raw->cdev, &raw->dev);
    put_device(&raw->dev);
}

int hidraw_init(void)
{
    int ret = alloc_chrdev_region(&hidraw_devt, HIDRAW_FIRST_MINOR, HIDRAW_MAX_DEVICES, "hidraw");
    if (ret)
        return ret;
    ret = class_register(&hidraw_class);
    if (ret)
        unregister_chrdev_region(hidraw_devt, HIDRAW_MAX_DEVICES);
    return ret;
}

void hidraw_exit(void)
{
    class_unregister(&hidraw_class);
    unregister_chrdev_region(hidraw_devt, HIDRAW_MAX_DEVICES);
}
