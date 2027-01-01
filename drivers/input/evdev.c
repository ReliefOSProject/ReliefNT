/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/cdev.h>
#include <linux/compiler.h>
#include <linux/fcntl.h>
#include <linux/init.h>
#include <linux/input/mt.h>
#include <linux/major.h>
#include <linux/poll.h>
#include <linux/uaccess.h>

#define EVDEV_MINOR_BASE 64
#define EVDEV_MINORS 32
#define EVDEV_MIN_BUFFER_SIZE 64U
#define EVDEV_BUF_PACKETS 8

struct evdev {
    int open;
    struct input_handle handle;
    struct evdev_client *grab;
    struct list_head client_list;
    spinlock_t client_lock;
    struct mutex mutex;
    bool exist;
    struct device dev;
    struct cdev cdev;
};

struct evdev_client {
    unsigned int head, tail, packet_head;
    spinlock_t buffer_lock;
    wait_queue_head_t wait;
    struct evdev *evdev;
    struct list_head node;
    enum input_clock_type clk_type;
    bool revoked;
    unsigned long *evmasks[EV_CNT];
    unsigned int bufsize;
    struct input_event buffer[];
};

static unsigned int evdev_get_mask_cnt(unsigned int type)
{
    static const unsigned int counts[EV_CNT] = {
        [EV_SYN] = EV_CNT, [EV_KEY] = KEY_CNT, [EV_REL] = REL_CNT,
        [EV_ABS] = ABS_CNT, [EV_MSC] = MSC_CNT, [EV_SW] = SW_CNT,
        [EV_LED] = LED_CNT, [EV_SND] = SND_CNT, [EV_FF] = FF_CNT,
    };
    return type < EV_CNT ? counts[type] : 0;
}

static bool evdev_is_filtered(struct evdev_client *client, unsigned int type, unsigned int code)
{
    if (!type || type >= EV_CNT) return false;
    if (client->evmasks[0] && !test_bit(type, client->evmasks[0])) return true;
    return code < evdev_get_mask_cnt(type) && client->evmasks[type] &&
           !test_bit(code, client->evmasks[type]);
}

static void evdev_set_time(struct input_event *event, ktime_t time)
{
    s64 us = ktime_to_us(time);
    event->input_event_sec = us / 1000000;
    event->input_event_usec = us % 1000000;
}

static void evdev_queue_event(struct evdev_client *client, const struct input_event *event)
{
    unsigned int mask = client->bufsize - 1;
    client->buffer[client->head] = *event;
    client->head = (client->head + 1) & mask;
    if (client->tail == client->head) {
        /* Discard the old frames and retain the latest update after the marker. */
        client->tail = client->packet_head = (client->head - 2) & mask;
        struct input_event *dropped = &client->buffer[client->tail];
        *dropped = *event;
        dropped->type = EV_SYN;
        dropped->code = SYN_DROPPED;
        dropped->value = 0;
    }
    if (event->type == EV_SYN && event->code == SYN_REPORT)
        client->packet_head = client->head;
}

static void evdev_queue_syn_dropped(struct evdev_client *client)
{
    struct input_event event = { .type = EV_SYN, .code = SYN_DROPPED };
    ktime_t now = client->clk_type == INPUT_CLK_MONO ? ktime_get() :
                  client->clk_type == INPUT_CLK_BOOT ? ktime_get_boottime() : ktime_get_real();
    evdev_set_time(&event, now);
    evdev_queue_event(client, &event);
}

static void evdev_pass_values(struct evdev_client *client, const struct input_value *vals,
                               unsigned int count, const ktime_t *timestamp)
{
    struct input_event event = {};
    bool report = false;
    spin_lock(&client->buffer_lock);
    if (!client->revoked) {
        evdev_set_time(&event, timestamp[client->clk_type]);
        for (unsigned int i = 0; i < count; ++i) {
            if (evdev_is_filtered(client, vals[i].type, vals[i].code)) continue;
            if (vals[i].type == EV_SYN && vals[i].code == SYN_REPORT) {
                if (client->head == client->packet_head) continue;
                report = true;
            }
            event.type = vals[i].type;
            event.code = vals[i].code;
            event.value = vals[i].value;
            evdev_queue_event(client, &event);
        }
    }
    spin_unlock(&client->buffer_lock);
    if (report) wake_up_interruptible_poll(&client->wait, POLLIN | POLLRDNORM);
}

static unsigned int evdev_events(struct input_handle *handle, struct input_value *vals,
                                  unsigned int count)
{
    struct evdev *evdev = handle->private;
    struct evdev_client *client;
    const ktime_t *timestamp = input_get_timestamp(handle->dev);
    spin_lock(&evdev->client_lock);
    if (evdev->grab) evdev_pass_values(evdev->grab, vals, count, timestamp);
    else list_for_each_entry(client, &evdev->client_list, node)
        evdev_pass_values(client, vals, count, timestamp);
    spin_unlock(&evdev->client_lock);
    return count;
}

static int evdev_grab(struct evdev *evdev, struct evdev_client *client)
{
    unsigned long flags;
    if (evdev->grab) return -EBUSY;
    int err = input_grab_device(&evdev->handle);
    if (err) return err;
    spin_lock_irqsave(&evdev->client_lock, flags);
    evdev->grab = client;
    spin_unlock_irqrestore(&evdev->client_lock, flags);
    return 0;
}

static int evdev_ungrab(struct evdev *evdev, struct evdev_client *client)
{
    unsigned long flags;
    if (evdev->grab != client) return -EINVAL;
    spin_lock_irqsave(&evdev->client_lock, flags);
    evdev->grab = NULL;
    spin_unlock_irqrestore(&evdev->client_lock, flags);
    input_release_device(&evdev->handle);
    return 0;
}

static int evdev_open(struct inode *inode, struct file *file)
{
    struct evdev *evdev = container_of(inode->i_cdev, struct evdev, cdev);
    unsigned long flags;
    int err = mutex_lock_interruptible(&evdev->mutex);
    if (err) return err;
    if (!evdev->exist) {
        err = -ENODEV;
        goto out;
    }
    size_t requested = (size_t)evdev->handle.dev->hint_events_per_packet * EVDEV_BUF_PACKETS;
    if (requested > (1U << 31)) {
        err = -ENOMEM;
        goto out;
    }
    unsigned int size = EVDEV_MIN_BUFFER_SIZE;
    while (size < requested) size <<= 1;
    struct evdev_client *client = kzalloc(sizeof(*client) + size * sizeof(*client->buffer), GFP_KERNEL);
    if (!client) {
        err = -ENOMEM;
        goto out;
    }
    client->bufsize = size;
    client->evdev = evdev;
    spin_lock_init(&client->buffer_lock);
    init_waitqueue_head(&client->wait);
    spin_lock_irqsave(&evdev->client_lock, flags);
    list_add_tail(&client->node, &evdev->client_list);
    spin_unlock_irqrestore(&evdev->client_lock, flags);
    if (!evdev->open) err = input_open_device(&evdev->handle);
    if (err) {
        spin_lock_irqsave(&evdev->client_lock, flags);
        list_del(&client->node);
        spin_unlock_irqrestore(&evdev->client_lock, flags);
        kfree(client);
        goto out;
    }
    ++evdev->open;
    file->private_data = client;
    err = stream_open(inode, file);
out:
    mutex_unlock(&evdev->mutex);
    return err;
}

static int evdev_release(struct inode *inode, struct file *file)
{
    struct evdev_client *client = file->private_data;
    struct evdev *evdev = client->evdev;
    unsigned long flags;
    (void)inode;
    mutex_lock(&evdev->mutex);
    if (evdev->exist && !client->revoked) {
        evdev_ungrab(evdev, client);
        input_flush_device(&evdev->handle, file);
    }
    spin_lock_irqsave(&evdev->client_lock, flags);
    list_del(&client->node);
    spin_unlock_irqrestore(&evdev->client_lock, flags);
    if (!--evdev->open && evdev->exist) input_close_device(&evdev->handle);
    mutex_unlock(&evdev->mutex);
    for (unsigned int i = 0; i < EV_CNT; ++i) kfree(client->evmasks[i]);
    kfree(client);
    return 0;
}

static bool evdev_dead(struct evdev_client *client)
{
    return !READ_ONCE(client->evdev->exist) || READ_ONCE(client->revoked);
}

static bool evdev_pending(struct evdev_client *client)
{
    return READ_ONCE(client->packet_head) != READ_ONCE(client->tail);
}

static bool evdev_fetch_next_event(struct evdev_client *client, struct input_event *event)
{
    unsigned long flags;
    spin_lock_irqsave(&client->buffer_lock, flags);
    bool pending = evdev_pending(client);
    if (pending) {
        *event = client->buffer[client->tail];
        client->tail = (client->tail + 1) & (client->bufsize - 1);
    }
    spin_unlock_irqrestore(&client->buffer_lock, flags);
    return pending;
}

static ssize_t evdev_read(struct file *file, char __user *buffer, size_t count, loff_t *ppos)
{
    struct evdev_client *client = file->private_data;
    struct input_event event;
    size_t bytes = 0;
    (void)ppos;
    if (count && count < sizeof(event)) return -EINVAL;
    for (;;) {
        if (evdev_dead(client)) return -ENODEV;
        if (!evdev_pending(client) && (file->f_flags & O_NONBLOCK)) return -EAGAIN;
        if (!count) return 0;
        while (count - bytes >= sizeof(event) && evdev_fetch_next_event(client, &event)) {
            if (copy_to_user(buffer + bytes, &event, sizeof(event))) return -EFAULT;
            bytes += sizeof(event);
        }
        if (bytes) return bytes;
        if (file->f_flags & O_NONBLOCK) continue;
        int err = wait_event_interruptible(client->wait, evdev_pending(client) || evdev_dead(client));
        if (err) return err;
    }
}

static ssize_t evdev_write(struct file *file, const char __user *buffer, size_t count, loff_t *ppos)
{
    struct evdev_client *client = file->private_data;
    struct evdev *evdev = client->evdev;
    struct input_event event;
    (void)ppos;
    if (count > 4096) count = 4096;
    if (count && count < sizeof(event)) return -EINVAL;
    ssize_t result = mutex_lock_interruptible(&evdev->mutex);
    if (result) return result;
    if (evdev_dead(client)) result = -ENODEV;
    while (result >= 0 && result + sizeof(event) <= count) {
        if (copy_from_user(&event, buffer + result, sizeof(event))) {
            result = -EFAULT;
            break;
        }
        input_inject_event(&evdev->handle, event.type, event.code, event.value);
        result += sizeof(event);
    }
    mutex_unlock(&evdev->mutex);
    return result;
}

static __poll_t evdev_poll(struct file *file, poll_table *wait)
{
    struct evdev_client *client = file->private_data;
    poll_wait(file, &client->wait, wait);
    __poll_t mask = evdev_dead(client) ? POLLHUP | POLLERR : POLLOUT | POLLWRNORM;
    if (evdev_pending(client)) mask |= POLLIN | POLLRDNORM;
    return mask;
}

static int evdev_set_clk_type(struct evdev_client *client, int clockid)
{
    unsigned long flags;
    enum input_clock_type type;
    switch (clockid) {
    case CLOCK_MONOTONIC: type = INPUT_CLK_MONO; break;
    case CLOCK_BOOTTIME: type = INPUT_CLK_BOOT; break;
    case CLOCK_REALTIME: type = INPUT_CLK_REAL; break;
    default: return -EINVAL;
    }
    spin_lock_irqsave(&client->buffer_lock, flags);
    if (client->clk_type != type) {
        client->clk_type = type;
        if (client->head != client->tail) {
            client->head = client->packet_head = client->tail;
            evdev_queue_syn_dropped(client);
        }
    }
    spin_unlock_irqrestore(&client->buffer_lock, flags);
    return 0;
}

static int evdev_copy_result(void __user *dest, unsigned int size,
                              const void *source, unsigned int length)
{
    if (length > size) length = size;
    if (length && copy_to_user(dest, source, length)) return -EFAULT;
    return length;
}

static int evdev_string(void __user *dest, unsigned int size, const char *source)
{
    return source ? evdev_copy_result(dest, size, source, strlen(source) + 1) : -ENOENT;
}

static int evdev_bits(struct input_dev *dev, unsigned int type, unsigned int size, void __user *p)
{
    const unsigned long *bits;
    switch (type) {
    case 0: bits = dev->evbit; break;
    case EV_KEY: bits = dev->keybit; break;
    case EV_REL: bits = dev->relbit; break;
    case EV_ABS: bits = dev->absbit; break;
    case EV_MSC: bits = dev->mscbit; break;
    case EV_LED: bits = dev->ledbit; break;
    case EV_SND: bits = dev->sndbit; break;
    case EV_FF: bits = dev->ffbit; break;
    case EV_SW: bits = dev->swbit; break;
    default: return -EINVAL;
    }
    return evdev_copy_result(p, size, bits, BITS_TO_LONGS(evdev_get_mask_cnt(type)) * sizeof(*bits));
}

/* After a state query, stale events of the requested type must not undo the
 * snapshot. Compact the ring in place while retaining all other reports. */
static void evdev_flush_queue(struct evdev_client *client, unsigned int type)
{
    unsigned int mask = client->bufsize - 1;
    unsigned int out = client->tail;
    client->packet_head = out;
    for (unsigned int i = out; i != client->head; i = (i + 1) & mask) {
        struct input_event *event = &client->buffer[i];
        if (event->type == type) continue;
        bool sync = event->type == EV_SYN && event->code == SYN_REPORT;
        if (sync && client->packet_head == out) continue;
        client->buffer[out] = *event;
        out = (out + 1) & mask;
        if (sync) client->packet_head = out;
    }
    client->head = out;
}

static int evdev_get_state(struct evdev_client *client, unsigned int type, const unsigned long *bits,
                            unsigned int size, void __user *p)
{
    struct input_dev *dev = client->evdev->handle.dev;
    DECLARE_BITMAP(snapshot, KEY_CNT);
    unsigned int count = evdev_get_mask_cnt(type);
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    spin_lock(&client->buffer_lock);
    bitmap_copy(snapshot, bits, count);
    evdev_flush_queue(client, type);
    spin_unlock(&client->buffer_lock);
    spin_unlock_irqrestore(&dev->event_lock, flags);
    int result = evdev_copy_result(p, size, snapshot, BITS_TO_LONGS(count) * sizeof(*bits));
    if (result < 0) {
        spin_lock_irqsave(&client->buffer_lock, flags);
        evdev_queue_syn_dropped(client);
        spin_unlock_irqrestore(&client->buffer_lock, flags);
    }
    return result;
}

static int evdev_mt_slots(struct input_dev *dev, unsigned int size, int __user *p)
{
    unsigned int code;
    if (size < sizeof(*p)) return -EINVAL;
    if (get_user(code, p)) return -EFAULT;
    if (!dev->mt || !input_is_mt_value(code)) return -EINVAL;
    unsigned int count = size / sizeof(*p) - 1;
    if (count > (unsigned int)dev->mt->num_slots) count = dev->mt->num_slots;
    if (!count) return 0;
    int *values = kmalloc_array(count, sizeof(*values), GFP_KERNEL);
    if (!values) return -ENOMEM;
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    for (unsigned int i = 0; i < count; ++i)
        values[i] = input_mt_get_value(&dev->mt->slots[i], code);
    spin_unlock_irqrestore(&dev->event_lock, flags);
    int err = copy_to_user(p + 1, values, count * sizeof(*values)) ? -EFAULT : 0;
    kfree(values);
    return err;
}

static int evdev_mask(struct evdev_client *client, const struct input_mask *request, bool write)
{
    unsigned int type = request->type, count = evdev_get_mask_cnt(type);
    u8 __user *codes = (u8 __user *)(unsigned long)request->codes_ptr;
    unsigned int size = BITS_TO_LONGS(count) * sizeof(unsigned long);
    unsigned int bytes = request->codes_size < size ? request->codes_size : size;
    if (write) {
        if (!count) return 0;
        if (request->codes_size % sizeof(unsigned long)) return -EINVAL;
        unsigned long *mask = kzalloc(size, GFP_KERNEL);
        if (!mask) return -ENOMEM;
        if (bytes && copy_from_user(mask, codes, bytes)) {
            kfree(mask);
            return -EFAULT;
        }
        unsigned long flags;
        spin_lock_irqsave(&client->buffer_lock, flags);
        unsigned long *old = client->evmasks[type];
        client->evmasks[type] = mask;
        spin_unlock_irqrestore(&client->buffer_lock, flags);
        kfree(old);
        return 0;
    }
    if (bytes) {
        DECLARE_BITMAP(all, KEY_CNT);
        bitmap_fill(all, count);
        const unsigned long *mask = client->evmasks[type] ? client->evmasks[type] : all;
        if (copy_to_user(codes, mask, bytes)) return -EFAULT;
    }
    if (bytes < request->codes_size && clear_user(codes + bytes, request->codes_size - bytes))
        return -EFAULT;
    return 0;
}

static int evdev_keycode(struct input_dev *dev, unsigned int cmd, void __user *p)
{
    struct input_keymap_entry ke = {};
    bool write = _IOC_DIR(cmd) == _IOC_WRITE;
    bool legacy = cmd == EVIOCGKEYCODE || cmd == EVIOCSKEYCODE;
    if (legacy) {
        unsigned int pair[2] = {};
        if (copy_from_user(pair, p, write ? sizeof(pair) : sizeof(pair[0]))) return -EFAULT;
        ke.len = sizeof(pair[0]);
        memcpy(ke.scancode, pair, ke.len);
        ke.keycode = pair[1];
    } else {
        if (copy_from_user(&ke, p, sizeof(ke))) return -EFAULT;
        if (ke.len > sizeof(ke.scancode)) return -EINVAL;
    }
    if (write) return input_set_keycode(dev, &ke);
    int err = input_get_keycode(dev, &ke);
    if (err) return err;
    if (legacy) return put_user(ke.keycode, (unsigned int __user *)p + 1);
    return copy_to_user(p, &ke, sizeof(ke)) ? -EFAULT : 0;
}

static int evdev_abs(struct input_dev *dev, unsigned int code, bool write,
                      unsigned int size, void __user *p)
{
    struct input_absinfo abs = {};
    unsigned long flags;
    if (!dev->absinfo || (write && code == ABS_MT_SLOT)) return -EINVAL;
    if (size > sizeof(abs)) size = sizeof(abs);
    if (write && copy_from_user(&abs, p, size)) return -EFAULT;
    if (size < sizeof(abs)) abs.resolution = 0;
    spin_lock_irqsave(&dev->event_lock, flags);
    if (write) dev->absinfo[code] = abs;
    else abs = dev->absinfo[code];
    spin_unlock_irqrestore(&dev->event_lock, flags);
    return !write && copy_to_user(p, &abs, size) ? -EFAULT : 0;
}

static long evdev_do_ioctl(struct file *file, unsigned int cmd, void __user *p)
{
    struct evdev_client *client = file->private_data;
    struct evdev *evdev = client->evdev;
    struct input_dev *dev = evdev->handle.dev;
    unsigned int nr = _IOC_NR(cmd), size = _IOC_SIZE(cmd);
    unsigned long flags;
    int __user *ip = p;
    int value, rep[REP_CNT];
    struct input_mask mask;

    if (_IOC_TYPE(cmd) != 'E') return -EINVAL;
    switch (cmd) {
    case EVIOCGVERSION: return put_user(EV_VERSION, ip);
    case EVIOCGID: return copy_to_user(p, &dev->id, sizeof(dev->id)) ? -EFAULT : 0;
    case EVIOCGREP:
        if (!test_bit(EV_REP, dev->evbit)) return -ENOSYS;
        return copy_to_user(p, dev->rep, sizeof(dev->rep)) ? -EFAULT : 0;
    case EVIOCSREP:
        if (!test_bit(EV_REP, dev->evbit)) return -ENOSYS;
        if (copy_from_user(rep, p, sizeof(rep))) return -EFAULT;
        input_inject_event(&evdev->handle, EV_REP, REP_DELAY, rep[REP_DELAY]);
        input_inject_event(&evdev->handle, EV_REP, REP_PERIOD, rep[REP_PERIOD]);
        return 0;
    case EVIOCGKEYCODE: case EVIOCSKEYCODE:
    case EVIOCGKEYCODE_V2: case EVIOCSKEYCODE_V2:
        return evdev_keycode(dev, cmd, p);
    case EVIOCGEFFECTS: return put_user(0, ip);
    case EVIOCRMFF: case EVIOCSFF: return -ENOSYS;
    case EVIOCGRAB: return p ? evdev_grab(evdev, client) : evdev_ungrab(evdev, client);
    case EVIOCREVOKE:
        if (p) return -EINVAL;
        spin_lock_irqsave(&client->buffer_lock, flags);
        WRITE_ONCE(client->revoked, true);
        spin_unlock_irqrestore(&client->buffer_lock, flags);
        evdev_ungrab(evdev, client);
        input_flush_device(&evdev->handle, file);
        wake_up_interruptible_poll(&client->wait, POLLHUP | POLLERR);
        return 0;
    case EVIOCSCLOCKID:
        if (get_user(value, ip)) return -EFAULT;
        return evdev_set_clk_type(client, value);
    case EVIOCGMASK: case EVIOCSMASK:
        if (copy_from_user(&mask, p, sizeof(mask))) return -EFAULT;
        return evdev_mask(client, &mask, cmd == EVIOCSMASK);
    }
    if (_IOC_DIR(cmd) == _IOC_READ) {
        switch (nr) {
        case _IOC_NR(EVIOCGNAME(0)): return evdev_string(p, size, dev->name);
        case _IOC_NR(EVIOCGPHYS(0)): return evdev_string(p, size, dev->phys);
        case _IOC_NR(EVIOCGUNIQ(0)): return evdev_string(p, size, dev->uniq);
        case _IOC_NR(EVIOCGPROP(0)): return evdev_copy_result(p, size, dev->propbit, sizeof(dev->propbit));
        case _IOC_NR(EVIOCGMTSLOTS(0)): return evdev_mt_slots(dev, size, ip);
        case _IOC_NR(EVIOCGKEY(0)): return evdev_get_state(client, EV_KEY, dev->key, size, p);
        case _IOC_NR(EVIOCGLED(0)): return evdev_get_state(client, EV_LED, dev->led, size, p);
        case _IOC_NR(EVIOCGSND(0)): return evdev_get_state(client, EV_SND, dev->snd, size, p);
        case _IOC_NR(EVIOCGSW(0)): return evdev_get_state(client, EV_SW, dev->sw, size, p);
        }
        if ((nr & ~EV_MAX) == _IOC_NR(EVIOCGBIT(0, 0)))
            return evdev_bits(dev, nr & EV_MAX, size, p);
        if ((nr & ~ABS_MAX) == _IOC_NR(EVIOCGABS(0)))
            return evdev_abs(dev, nr & ABS_MAX, false, size, p);
    } else if (_IOC_DIR(cmd) == _IOC_WRITE && (nr & ~ABS_MAX) == _IOC_NR(EVIOCSABS(0))) {
        return evdev_abs(dev, nr & ABS_MAX, true, size, p);
    }
    return -EINVAL;
}

static long evdev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct evdev_client *client = file->private_data;
    struct evdev *evdev = client->evdev;
    long result = mutex_lock_interruptible(&evdev->mutex);
    if (result) return result;
    result = evdev_dead(client) ? -ENODEV : evdev_do_ioctl(file, cmd, (void __user *)arg);
    mutex_unlock(&evdev->mutex);
    return result;
}

static const struct file_operations evdev_fops = {
    .owner = THIS_MODULE,
    .open = evdev_open,
    .release = evdev_release,
    .read = evdev_read,
    .write = evdev_write,
    .poll = evdev_poll,
    .unlocked_ioctl = evdev_ioctl,
};

static void evdev_free(struct device *device)
{
    kfree(container_of(device, struct evdev, dev));
}

static void evdev_cleanup(struct evdev *evdev)
{
    struct evdev_client *client;
    unsigned long flags;
    mutex_lock(&evdev->mutex);
    WRITE_ONCE(evdev->exist, false);
    spin_lock_irqsave(&evdev->client_lock, flags);
    evdev->grab = NULL;
    list_for_each_entry(client, &evdev->client_list, node)
        wake_up_interruptible_poll(&client->wait, POLLHUP | POLLERR);
    spin_unlock_irqrestore(&evdev->client_lock, flags);
    if (evdev->open) {
        input_flush_device(&evdev->handle, NULL);
        input_close_device(&evdev->handle);
    }
    mutex_unlock(&evdev->mutex);
    input_unregister_handle(&evdev->handle);
}

/** @brief Bind one character device per matching input device. */
static int evdev_connect(struct input_handler *handler, struct input_dev *dev,
                         const struct input_device_id *id)
{
    (void)id;
    int minor = input_get_new_minor(EVDEV_MINOR_BASE, EVDEV_MINORS, true);
    if (minor < 0) return minor;
    int err = -ENOMEM;
    struct evdev *evdev = kzalloc(sizeof(*evdev), GFP_KERNEL);
    if (!evdev) goto free_minor;
    mutex_init(&evdev->mutex);
    spin_lock_init(&evdev->client_lock);
    INIT_LIST_HEAD(&evdev->client_list);
    device_initialize(&evdev->dev);
    evdev->dev.parent = &dev->dev;
    evdev->dev.class = &input_class;
    evdev->dev.devt = MKDEV(INPUT_MAJOR, minor);
    evdev->dev.release = evdev_free;
    int number = minor < EVDEV_MINOR_BASE + EVDEV_MINORS ? minor - EVDEV_MINOR_BASE : minor;
    err = dev_set_name(&evdev->dev, "event%d", number);
    if (err) goto put;
    evdev->handle = (struct input_handle) {
        .dev = dev, .handler = handler, .private = evdev, .name = dev_name(&evdev->dev),
    };
    evdev->exist = true;
    err = input_register_handle(&evdev->handle);
    if (err) goto put;
    cdev_init(&evdev->cdev, &evdev_fops);
    evdev->cdev.owner = THIS_MODULE;
    err = cdev_device_add(&evdev->cdev, &evdev->dev);
    if (!err) return 0;
    evdev_cleanup(evdev);
put:
    put_device(&evdev->dev);
free_minor:
    input_free_minor(minor);
    return err;
}

static void evdev_disconnect(struct input_handle *handle)
{
    struct evdev *evdev = handle->private;
    cdev_device_del(&evdev->cdev, &evdev->dev);
    evdev_cleanup(evdev);
    input_free_minor(MINOR(evdev->dev.devt));
    put_device(&evdev->dev);
}

static const struct input_device_id evdev_ids[] = {
    { .driver_info = 1 }, {}
};

static struct input_handler evdev_handler = {
    .name = "evdev",
    .events = evdev_events,
    .connect = evdev_connect,
    .disconnect = evdev_disconnect,
    .legacy_minors = true,
    .minor = EVDEV_MINOR_BASE,
    .id_table = evdev_ids,
};

static int __init evdev_init(void)
{
    return input_register_handler(&evdev_handler);
}
device_initcall(evdev_init);
