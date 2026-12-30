/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/anon_inodes.h>
#include <linux/bitmap.h>
#include <linux/compiler.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/interrupt.h>
#include <linux/kfifo.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include "gpiolib.h"

#define GPIO_V2_LINE_DIRECTION_FLAGS (GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_OUTPUT)
#define GPIO_V2_LINE_EDGE_FLAGS (GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING)
#define GPIO_V2_LINE_DRIVE_FLAGS (GPIO_V2_LINE_FLAG_OPEN_DRAIN | GPIO_V2_LINE_FLAG_OPEN_SOURCE)
#define GPIO_V2_LINE_BIAS_FLAGS (GPIO_V2_LINE_FLAG_BIAS_PULL_UP | GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN | \
                                 GPIO_V2_LINE_FLAG_BIAS_DISABLED)
#define GPIO_V2_LINE_VALID_FLAGS (GPIO_V2_LINE_FLAG_ACTIVE_LOW | GPIO_V2_LINE_DIRECTION_FLAGS | \
                                  GPIO_V2_LINE_EDGE_FLAGS | GPIO_V2_LINE_DRIVE_FLAGS | \
                                  GPIO_V2_LINE_BIAS_FLAGS | GPIO_V2_LINE_FLAG_EVENT_CLOCK_REALTIME | \
                                  GPIO_V2_LINE_FLAG_EVENT_CLOCK_HTE)

struct gpio_chardev_data {
    struct gpio_device *gdev;
    wait_queue_head_t wait;
    spinlock_t lock;
    struct notifier_block lineinfo_changed_nb, device_unregistered_nb;
    DECLARE_KFIFO(events, struct gpio_v2_line_info_changed, 32);
    unsigned int watch_abi_version;
    unsigned long watched_lines[];
};

struct linereq;
struct line {
    struct gpio_desc *desc;
    struct linereq *req;
    u64 edflags;
    int irq;
    u64 timestamp_ns;
    u32 line_seqno;
    bool sw_debounced, level;
    struct delayed_work work;
};

struct linereq {
    struct gpio_device *gdev;
    struct mutex config_mutex;
    struct notifier_block device_unregistered_nb;
    wait_queue_head_t wait;
    spinlock_t lock;
    unsigned int num_lines;
    u32 event_buffer_size, seqno;
    DECLARE_KFIFO_PTR(events, struct gpio_v2_line_event);
    bool v1, v1_event;
    struct line lines[];
};

static bool gpio_device_gone(struct gpio_device *gdev)
{
    return !READ_ONCE(gdev->chip);
}

static void gpio_desc_to_lineinfo(struct gpio_desc *desc, struct gpio_v2_line_info *info)
{
    unsigned int offset = gpio_chip_hwgpio(desc);
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    memset(info, 0, sizeof(*info));
    info->offset = offset;
    if (gc && desc->name) strscpy(info->name, desc->name, sizeof(info->name));
    mutex_lock(&desc->mutex);
    unsigned long flags = READ_ONCE(desc->flags);
    if (!gc || !gpiochip_line_is_valid(gc, offset) || test_bit(FLAG_REQUESTED, &flags) ||
        test_bit(FLAG_USED_AS_IRQ, &flags)) info->flags |= GPIO_V2_LINE_FLAG_USED;
    if (desc->label) strscpy(info->consumer, desc->label, sizeof(info->consumer));
    info->flags |= test_bit(FLAG_IS_OUT, &flags) ? GPIO_V2_LINE_FLAG_OUTPUT : GPIO_V2_LINE_FLAG_INPUT;
    if (test_bit(FLAG_ACTIVE_LOW, &flags)) info->flags |= GPIO_V2_LINE_FLAG_ACTIVE_LOW;
    if (test_bit(FLAG_OPEN_DRAIN, &flags)) info->flags |= GPIO_V2_LINE_FLAG_OPEN_DRAIN;
    if (test_bit(FLAG_OPEN_SOURCE, &flags)) info->flags |= GPIO_V2_LINE_FLAG_OPEN_SOURCE;
    if (test_bit(FLAG_PULL_UP, &flags)) info->flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_UP;
    if (test_bit(FLAG_PULL_DOWN, &flags)) info->flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN;
    if (test_bit(FLAG_BIAS_DISABLE, &flags)) info->flags |= GPIO_V2_LINE_FLAG_BIAS_DISABLED;
    if (test_bit(FLAG_EDGE_RISING, &flags)) info->flags |= GPIO_V2_LINE_FLAG_EDGE_RISING;
    if (test_bit(FLAG_EDGE_FALLING, &flags)) info->flags |= GPIO_V2_LINE_FLAG_EDGE_FALLING;
    if (test_bit(FLAG_EVENT_CLOCK_REALTIME, &flags)) info->flags |= GPIO_V2_LINE_FLAG_EVENT_CLOCK_REALTIME;
    if (desc->debounce_period_us) {
        info->num_attrs = 1;
        info->attrs[0].id = GPIO_V2_LINE_ATTR_ID_DEBOUNCE;
        info->attrs[0].debounce_period_us = desc->debounce_period_us;
    }
    mutex_unlock(&desc->mutex);
    srcu_read_unlock(&gdev->srcu, idx);
}

static const struct gpio_v2_line_attribute *line_attr(const struct gpio_v2_line_config *cfg,
                                                       unsigned int index, u32 id)
{
    for (unsigned int i = 0; i < cfg->num_attrs; ++i)
        if (cfg->attrs[i].attr.id == id && (cfg->attrs[i].mask & BIT_ULL(index)))
            return &cfg->attrs[i].attr;
    return NULL;
}

static u64 gpio_v2_line_config_flags(const struct gpio_v2_line_config *cfg, unsigned int index)
{
    const struct gpio_v2_line_attribute *a = line_attr(cfg, index, GPIO_V2_LINE_ATTR_ID_FLAGS);
    return a ? a->flags : cfg->flags;
}

static int gpio_v2_line_config_validate(const struct gpio_v2_line_config *cfg, unsigned int n)
{
    if (cfg->num_attrs > GPIO_V2_LINE_NUM_ATTRS_MAX || memchr_inv(cfg->padding, 0, sizeof(cfg->padding)))
        return -EINVAL;
    for (unsigned int i = 0; i < n; ++i) {
        u64 f = gpio_v2_line_config_flags(cfg, i);
        u64 bias = f & GPIO_V2_LINE_BIAS_FLAGS;
        if (f & ~GPIO_V2_LINE_VALID_FLAGS) return -EINVAL;
        if (f & GPIO_V2_LINE_FLAG_EVENT_CLOCK_HTE) return -EOPNOTSUPP;
        if ((f & GPIO_V2_LINE_DIRECTION_FLAGS) == GPIO_V2_LINE_DIRECTION_FLAGS ||
            (f & GPIO_V2_LINE_DRIVE_FLAGS) == GPIO_V2_LINE_DRIVE_FLAGS ||
            ((f & GPIO_V2_LINE_DRIVE_FLAGS) && !(f & GPIO_V2_LINE_FLAG_OUTPUT)) ||
            ((f & GPIO_V2_LINE_EDGE_FLAGS) && !(f & GPIO_V2_LINE_FLAG_INPUT)) ||
            (bias && !(f & GPIO_V2_LINE_DIRECTION_FLAGS)) || (bias & (bias - 1)))
            return -EINVAL;
        if (line_attr(cfg, i, GPIO_V2_LINE_ATTR_ID_DEBOUNCE) && !(f & GPIO_V2_LINE_FLAG_INPUT))
            return -EINVAL;
    }
    return 0;
}

static unsigned long line_lookup_flags(u64 flags)
{
    unsigned long lookup = 0;
    if (flags & GPIO_V2_LINE_FLAG_ACTIVE_LOW) lookup |= GPIO_ACTIVE_LOW;
    if (flags & GPIO_V2_LINE_FLAG_OPEN_DRAIN) lookup |= GPIO_OPEN_DRAIN;
    if (flags & GPIO_V2_LINE_FLAG_OPEN_SOURCE) lookup |= GPIO_OPEN_SOURCE;
    if (flags & GPIO_V2_LINE_FLAG_BIAS_PULL_UP) lookup |= GPIO_PULL_UP;
    if (flags & GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN) lookup |= GPIO_PULL_DOWN;
    if (flags & GPIO_V2_LINE_FLAG_BIAS_DISABLED) lookup |= GPIO_PULL_DISABLE;
    return lookup;
}

static enum gpiod_flags line_direction(const struct gpio_v2_line_config *cfg, unsigned int i, u64 flags)
{
    if (flags & GPIO_V2_LINE_FLAG_INPUT) return GPIOD_IN;
    if (!(flags & GPIO_V2_LINE_FLAG_OUTPUT)) return GPIOD_ASIS;
    const struct gpio_v2_line_attribute *a = line_attr(cfg, i, GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES);
    return a && (a->values & BIT_ULL(i)) ? GPIOD_OUT_HIGH : GPIOD_OUT_LOW;
}

static u64 line_event_timestamp(struct line *line)
{
    return line->edflags & GPIO_V2_LINE_FLAG_EVENT_CLOCK_REALTIME ? ktime_get_real_ns() : ktime_get_ns();
}

static void linereq_put_event(struct line *line, bool rising, u64 timestamp)
{
    struct linereq *lr = line->req;
    unsigned long flags;
    struct gpio_v2_line_event event = {
        .timestamp_ns = timestamp,
        .id = rising ? GPIO_V2_LINE_EVENT_RISING_EDGE : GPIO_V2_LINE_EVENT_FALLING_EDGE,
        .offset = gpio_chip_hwgpio(line->desc),
    };
    spin_lock_irqsave(&lr->lock, flags);
    event.line_seqno = ++line->line_seqno;
    event.seqno = ++lr->seqno;
    if (kfifo_is_full(&lr->events)) {
        if (lr->v1_event) {
            spin_unlock_irqrestore(&lr->lock, flags);
            return;
        }
        kfifo_skip(&lr->events);
    }
    kfifo_put(&lr->events, event);
    spin_unlock_irqrestore(&lr->lock, flags);
    wake_up_interruptible(&lr->wait);
}

static irqreturn_t edge_irq_handler(int irq, void *data)
{
    struct line *line = data;
    (void)irq;
    line->timestamp_ns = line_event_timestamp(line);
    return IRQ_WAKE_THREAD;
}

static irqreturn_t edge_irq_thread(int irq, void *data)
{
    struct line *line = data;
    u64 edges = line->edflags & GPIO_V2_LINE_EDGE_FLAGS;
    int value = edges == GPIO_V2_LINE_FLAG_EDGE_RISING;
    (void)irq;
    if (edges == GPIO_V2_LINE_EDGE_FLAGS) value = gpiod_get_value_cansleep(line->desc);
    if (value >= 0 && edges)
        linereq_put_event(line, value, line->timestamp_ns ?: line_event_timestamp(line));
    line->timestamp_ns = 0;
    return IRQ_HANDLED;
}

static irqreturn_t debounce_irq_handler(int irq, void *data)
{
    struct line *line = data;
    (void)irq;
    mod_delayed_work(system_wq, &line->work, usecs_to_jiffies(line->desc->debounce_period_us));
    return IRQ_HANDLED;
}

static void debounce_work_func(struct work_struct *work)
{
    struct line *line = container_of(to_delayed_work(work), struct line, work);
    int level = gpiod_get_value_cansleep(line->desc);
    if (level < 0 || level == READ_ONCE(line->level)) return;
    WRITE_ONCE(line->level, !!level);
    if (line->edflags & (level ? GPIO_V2_LINE_FLAG_EDGE_RISING : GPIO_V2_LINE_FLAG_EDGE_FALLING))
        linereq_put_event(line, level, line_event_timestamp(line));
}

static void edge_detector_stop(struct line *line)
{
    if (line->irq > 0) {
        free_irq(line->irq, line);
        line->irq = 0;
    }
    if (line->sw_debounced) {
        cancel_delayed_work_sync(&line->work);
        line->sw_debounced = false;
    } else if (line->desc->debounce_period_us) {
        gpiod_set_debounce(line->desc, 0);
    }
    line->timestamp_ns = 0;
    line->edflags = 0;
    mutex_lock(&line->desc->mutex);
    line->desc->debounce_period_us = 0;
    clear_bit(FLAG_EDGE_RISING, &line->desc->flags);
    clear_bit(FLAG_EDGE_FALLING, &line->desc->flags);
    clear_bit(FLAG_EVENT_CLOCK_REALTIME, &line->desc->flags);
    mutex_unlock(&line->desc->mutex);
}

static int edge_detector_setup(struct line *line, const struct gpio_v2_line_config *cfg,
                               unsigned int i, u64 flags)
{
    struct gpio_desc *desc = line->desc;
    struct linereq *lr = line->req;
    const struct gpio_v2_line_attribute *a = line_attr(cfg, i, GPIO_V2_LINE_ATTR_ID_DEBOUNCE);
    unsigned int debounce = a ? a->debounce_period_us : 0;
    u64 edges = flags & GPIO_V2_LINE_EDGE_FLAGS;
    bool inverted = flags & GPIO_V2_LINE_FLAG_ACTIVE_LOW;
    unsigned long trigger = 0;
    int ret;

    if (edges && !kfifo_initialized(&lr->events)) {
        ret = kfifo_alloc(&lr->events, lr->event_buffer_size, GFP_KERNEL);
        if (ret) return ret;
    }
    if (debounce) {
        ret = gpiod_set_debounce(desc, debounce);
        if (ret == -ENOTSUPP) {
            ret = gpiod_get_value_cansleep(desc);
            if (ret < 0) return ret;
            line->level = !!ret;
            line->sw_debounced = true;
        } else if (ret) {
            return ret;
        }
    }
    mutex_lock(&desc->mutex);
    desc->debounce_period_us = debounce;
    if (edges & GPIO_V2_LINE_FLAG_EDGE_RISING) {
        set_bit(FLAG_EDGE_RISING, &desc->flags);
        trigger |= inverted ? IRQF_TRIGGER_FALLING : IRQF_TRIGGER_RISING;
    }
    if (edges & GPIO_V2_LINE_FLAG_EDGE_FALLING) {
        set_bit(FLAG_EDGE_FALLING, &desc->flags);
        trigger |= inverted ? IRQF_TRIGGER_RISING : IRQF_TRIGGER_FALLING;
    }
    if (flags & GPIO_V2_LINE_FLAG_EVENT_CLOCK_REALTIME)
        set_bit(FLAG_EVENT_CLOCK_REALTIME, &desc->flags);
    mutex_unlock(&desc->mutex);
    line->edflags = flags;
    if (!edges && !line->sw_debounced && !lr->v1_event) return 0;
    int irq = gpiod_to_irq(desc);
    if (irq <= 0) {
        ret = -ENXIO;
        goto err;
    }
    if (line->sw_debounced)
        ret = request_irq(irq, debounce_irq_handler, IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
                          desc->label, line);
    else
        ret = request_threaded_irq(irq, edge_irq_handler, edge_irq_thread, trigger | IRQF_ONESHOT,
                                   desc->label, line);
    if (ret) goto err;
    line->irq = irq;
    return 0;
err:
    edge_detector_stop(line);
    return ret;
}

static int linereq_set_config(struct linereq *lr, const struct gpio_v2_line_config *cfg)
{
    int ret = gpio_v2_line_config_validate(cfg, lr->num_lines);
    if (ret) return ret;
    for (unsigned int i = 0; i < lr->num_lines; ++i) {
        struct line *line = &lr->lines[i];
        struct gpio_desc *desc = line->desc;
        u64 flags = gpio_v2_line_config_flags(cfg, i);
        if (!lr->v1 && !(flags & GPIO_V2_LINE_DIRECTION_FLAGS)) continue;
        edge_detector_stop(line);
        mutex_lock(&desc->mutex);
        gpiod_clear_flags(desc);
        ret = gpiod_configure_flags(desc, NULL, line_lookup_flags(flags), line_direction(cfg, i, flags));
        mutex_unlock(&desc->mutex);
        if (ret) return ret;
        if (flags & GPIO_V2_LINE_FLAG_INPUT) {
            ret = edge_detector_setup(line, cfg, i, flags);
            if (ret) return ret;
        }
        gpiod_line_state_notify(desc, GPIO_V2_LINE_CHANGED_CONFIG);
    }
    return 0;
}

static int linereq_values(struct linereq *lr, struct gpio_v2_line_values *values, bool set)
{
    struct gpio_desc *descs[GPIO_V2_LINES_MAX];
    unsigned long bits = 0;
    unsigned int n = 0;
    for (unsigned int i = 0; i < lr->num_lines; ++i) {
        if (!(values->mask & BIT_ULL(i))) continue;
        struct gpio_desc *desc = lr->lines[i].desc;
        if (set && !test_bit(FLAG_IS_OUT, &desc->flags)) return -EPERM;
        if (values->bits & BIT_ULL(i)) set_bit(n, &bits);
        descs[n++] = desc;
    }
    if (!n) return -EINVAL;
    if (set) return gpiod_set_array_value_cansleep(n, descs, NULL, &bits);
    int ret = gpiod_get_array_value_cansleep(n, descs, NULL, &bits);
    if (ret) return ret;
    values->bits = 0;
    n = 0;
    for (unsigned int i = 0; i < lr->num_lines; ++i) {
        if (!(values->mask & BIT_ULL(i))) continue;
        struct line *line = &lr->lines[i];
        if (line->sw_debounced ? READ_ONCE(line->level) : test_bit(n, &bits))
            values->bits |= BIT_ULL(i);
        ++n;
    }
    return 0;
}

#ifdef CONFIG_GPIO_CDEV_V1
static int linehandle_config(struct gpio_v2_line_config *cfg, u32 f, const u8 *defaults, u32 n)
{
    if (f & ~(GPIOHANDLE_REQUEST_INPUT | GPIOHANDLE_REQUEST_OUTPUT | GPIOHANDLE_REQUEST_ACTIVE_LOW |
              GPIOHANDLE_REQUEST_OPEN_DRAIN | GPIOHANDLE_REQUEST_OPEN_SOURCE |
              GPIOHANDLE_REQUEST_BIAS_PULL_UP | GPIOHANDLE_REQUEST_BIAS_PULL_DOWN |
              GPIOHANDLE_REQUEST_BIAS_DISABLE)) return -EINVAL;
    if (f & GPIOHANDLE_REQUEST_INPUT) cfg->flags |= GPIO_V2_LINE_FLAG_INPUT;
    if (f & GPIOHANDLE_REQUEST_OUTPUT) cfg->flags |= GPIO_V2_LINE_FLAG_OUTPUT;
    if (f & GPIOHANDLE_REQUEST_ACTIVE_LOW) cfg->flags |= GPIO_V2_LINE_FLAG_ACTIVE_LOW;
    if (f & GPIOHANDLE_REQUEST_OPEN_DRAIN) cfg->flags |= GPIO_V2_LINE_FLAG_OPEN_DRAIN;
    if (f & GPIOHANDLE_REQUEST_OPEN_SOURCE) cfg->flags |= GPIO_V2_LINE_FLAG_OPEN_SOURCE;
    if (f & GPIOHANDLE_REQUEST_BIAS_PULL_UP) cfg->flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_UP;
    if (f & GPIOHANDLE_REQUEST_BIAS_PULL_DOWN) cfg->flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN;
    if (f & GPIOHANDLE_REQUEST_BIAS_DISABLE) cfg->flags |= GPIO_V2_LINE_FLAG_BIAS_DISABLED;
    if (defaults && (f & GPIOHANDLE_REQUEST_OUTPUT)) {
        cfg->num_attrs = 1;
        cfg->attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        cfg->attrs[0].mask = ~0ULL;
        for (u32 i = 0; i < n; ++i)
            if (defaults[i]) cfg->attrs[0].attr.values |= BIT_ULL(i);
    }
    return 0;
}

static long linehandle_ioctl(struct linereq *lr, unsigned int cmd, void __user *arg)
{
    struct gpiohandle_data data = {};
    struct gpio_v2_line_values values = { .mask = ~0ULL };
    if (lr->v1_event && cmd != GPIOHANDLE_GET_LINE_VALUES_IOCTL) return -EINVAL;
    switch (cmd) {
    case GPIOHANDLE_SET_CONFIG_IOCTL: {
        struct gpiohandle_config v1;
        struct gpio_v2_line_config cfg = {};
        if (copy_from_user(&v1, arg, sizeof(v1))) return -EFAULT;
        int ret = linehandle_config(&cfg, v1.flags, v1.default_values, lr->num_lines);
        return ret ?: linereq_set_config(lr, &cfg);
    }
    case GPIOHANDLE_GET_LINE_VALUES_IOCTL: {
        int ret = linereq_values(lr, &values, false);
        if (ret) return ret;
        for (u32 i = 0; i < lr->num_lines; ++i) data.values[i] = !!(values.bits & BIT_ULL(i));
        return copy_to_user(arg, &data, sizeof(data)) ? -EFAULT : 0;
    }
    case GPIOHANDLE_SET_LINE_VALUES_IOCTL:
        if (copy_from_user(&data, arg, sizeof(data))) return -EFAULT;
        for (u32 i = 0; i < lr->num_lines; ++i)
            if (data.values[i]) values.bits |= BIT_ULL(i);
        return linereq_values(lr, &values, true);
    default:
        return -EINVAL;
    }
}
#endif

static long linereq_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct linereq *lr = file->private_data;
    void __user *ip = (void __user *)arg;
    struct gpio_v2_line_values values;
    struct gpio_v2_line_config cfg;
    int idx = srcu_read_lock(&lr->gdev->srcu);
    int ret = -ENODEV;
    if (gpio_device_gone(lr->gdev)) goto out;
    mutex_lock(&lr->config_mutex);
#ifdef CONFIG_GPIO_CDEV_V1
    if (lr->v1) {
        ret = linehandle_ioctl(lr, cmd, ip);
        goto unlock;
    }
#endif
    switch (cmd) {
    case GPIO_V2_LINE_GET_VALUES_IOCTL:
    case GPIO_V2_LINE_SET_VALUES_IOCTL:
        ret = -EFAULT;
        if (copy_from_user(&values, ip, sizeof(values))) break;
        ret = linereq_values(lr, &values, cmd == GPIO_V2_LINE_SET_VALUES_IOCTL);
        if (!ret && cmd == GPIO_V2_LINE_GET_VALUES_IOCTL && copy_to_user(ip, &values, sizeof(values)))
            ret = -EFAULT;
        break;
    case GPIO_V2_LINE_SET_CONFIG_IOCTL:
        ret = copy_from_user(&cfg, ip, sizeof(cfg)) ? -EFAULT : linereq_set_config(lr, &cfg);
        break;
    default:
        ret = -EINVAL;
    }
#ifdef CONFIG_GPIO_CDEV_V1
unlock:
#endif
    mutex_unlock(&lr->config_mutex);
out:
    srcu_read_unlock(&lr->gdev->srcu, idx);
    return ret;
}

static __poll_t linereq_poll(struct file *file, poll_table *pt)
{
    struct linereq *lr = file->private_data;
    poll_wait(file, &lr->wait, pt);
    if (gpio_device_gone(lr->gdev)) return POLLERR | POLLHUP;
    return kfifo_is_empty(&lr->events) ? 0 : POLLIN | POLLRDNORM;
}

static ssize_t linereq_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    struct linereq *lr = file->private_data;
    struct gpio_v2_line_event event;
    size_t size = lr->v1_event ? sizeof(struct gpioevent_data) : sizeof(event);
    ssize_t done = 0;
    (void)pos;
    if (gpio_device_gone(lr->gdev)) return -ENODEV;
    if (count < size) return -EINVAL;
    while (count >= size) {
        if (!kfifo_out_spinlocked(&lr->events, &event, 1, &lr->lock)) {
            if (done) break;
            if (gpio_device_gone(lr->gdev)) return -ENODEV;
            if (file->f_flags & O_NONBLOCK) return -EAGAIN;
            int ret = wait_event_interruptible(lr->wait,
                !kfifo_is_empty(&lr->events) || gpio_device_gone(lr->gdev));
            if (ret) return ret;
            continue;
        }
        if (lr->v1_event) {
            struct gpioevent_data old;
            memset(&old, 0, sizeof(old));
            old.timestamp = event.timestamp_ns;
            old.id = event.id;
            if (copy_to_user(buf + done, &old, size)) return -EFAULT;
        } else if (copy_to_user(buf + done, &event, size)) {
            return -EFAULT;
        }
        done += size;
        count -= size;
    }
    return done;
}

/* Drop IRQ ownership while the controller still owns its irq_domain. */
static void linereq_stop(struct linereq *lr)
{
    mutex_lock(&lr->config_mutex);
    for (u32 i = 0; i < lr->num_lines; ++i)
        if (lr->lines[i].desc) edge_detector_stop(&lr->lines[i]);
    mutex_unlock(&lr->config_mutex);
}

static int linereq_unregistered_notify(struct notifier_block *nb, unsigned long action, void *data)
{
    struct linereq *lr = container_of(nb, struct linereq, device_unregistered_nb);
    (void)action;
    (void)data;
    linereq_stop(lr);
    wake_up_interruptible(&lr->wait);
    return NOTIFY_OK;
}

static void linereq_free(struct linereq *lr)
{
    linereq_stop(lr);
    if (lr->device_unregistered_nb.notifier_call)
        blocking_notifier_chain_unregister(&lr->gdev->device_notifier, &lr->device_unregistered_nb);
    for (u32 i = 0; i < lr->num_lines; ++i) gpiod_put(lr->lines[i].desc);
    kfifo_free(&lr->events);
    gpio_device_put(lr->gdev);
    kvfree(lr);
}

static int linereq_release(struct inode *inode, struct file *file)
{
    (void)inode;
    linereq_free(file->private_data);
    return 0;
}

static const struct file_operations line_fileops = {
    .owner = THIS_MODULE,
    .read = linereq_read,
    .poll = linereq_poll,
    .unlocked_ioctl = linereq_ioctl,
    .release = linereq_release,
};

#ifdef CONFIG_GPIO_CDEV_V1
static const struct file_operations linehandle_fileops = {
    .owner = THIS_MODULE,
    .unlocked_ioctl = linereq_ioctl,
    .release = linereq_release,
};
#endif

static int linereq_create(struct gpio_device *gdev, const struct gpio_v2_line_request *req,
                          unsigned int cmd, int __user *ufd)
{
    const struct gpio_v2_line_config *cfg = &req->config;
    const struct file_operations *fops = &line_fileops;
    const char *name = "gpio-line";
    struct linereq *lr;
    char label[GPIO_MAX_NAME_SIZE];
    int fd, ret;

    if (!req->num_lines || req->num_lines > GPIO_V2_LINES_MAX ||
        memchr_inv(req->padding, 0, sizeof(req->padding))) return -EINVAL;
    ret = gpio_v2_line_config_validate(cfg, req->num_lines);
    if (ret) return ret;
    lr = kvzalloc(sizeof(*lr) + sizeof(struct line) * req->num_lines, GFP_KERNEL);
    if (!lr) return -ENOMEM;
    lr->gdev = gpio_device_get(gdev);
    lr->num_lines = req->num_lines;
    mutex_init(&lr->config_mutex);
    spin_lock_init(&lr->lock);
    init_waitqueue_head(&lr->wait);
    lr->event_buffer_size = req->event_buffer_size ?: req->num_lines * 16;
    if (lr->event_buffer_size > GPIO_V2_LINES_MAX * 16) lr->event_buffer_size = GPIO_V2_LINES_MAX * 16;
    lr->v1 = cmd != GPIO_V2_GET_LINE_IOCTL;
#ifdef CONFIG_GPIO_CDEV_V1
    if (cmd == GPIO_GET_LINEEVENT_IOCTL) {
        lr->v1_event = true;
        name = "gpio-event";
    } else if (lr->v1) {
        name = "gpio-linehandle";
        fops = &linehandle_fileops;
    }
#endif
    strscpy(label, req->consumer, sizeof(label));
    for (u32 i = 0; i < req->num_lines; ++i) {
        struct line *line = &lr->lines[i];
        struct gpio_desc *desc = gpio_device_get_desc(gdev, req->offsets[i]);
        if (IS_ERR(desc)) {
            ret = PTR_ERR(desc);
            goto err;
        }
        u64 flags = gpio_v2_line_config_flags(cfg, i);
        gpio_device_get(gdev);
        ret = gpiod_request_config(desc, label[0] ? label : NULL, line_lookup_flags(flags),
                                   line_direction(cfg, i, flags));
        if (ret) {
            gpio_device_put(gdev);
            goto err;
        }
        line->desc = desc;
        line->req = lr;
        INIT_DELAYED_WORK(&line->work, debounce_work_func);
        if (flags & GPIO_V2_LINE_FLAG_INPUT) {
            ret = edge_detector_setup(line, cfg, i, flags);
            if (ret) goto err;
        }
        gpiod_line_state_notify(desc, GPIO_V2_LINE_CHANGED_REQUESTED);
    }
    lr->device_unregistered_nb.notifier_call = linereq_unregistered_notify;
    ret = blocking_notifier_chain_register(&gdev->device_notifier, &lr->device_unregistered_nb);
    if (ret) goto err;
    fd = get_unused_fd_flags(O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        ret = fd;
        goto err;
    }
    struct file *file = anon_inode_getfile(name, fops, lr, O_RDONLY | O_CLOEXEC);
    if (IS_ERR(file)) {
        put_unused_fd(fd);
        ret = PTR_ERR(file);
        goto err;
    }
    if (put_user(fd, ufd)) {
        put_unused_fd(fd);
        fput(file);
        return -EFAULT;
    }
    fd_install(fd, file);
    return 0;
err:
    linereq_free(lr);
    return ret;
}

#ifdef CONFIG_GPIO_CDEV_V1
static void gpio_v2_line_info_to_v1(const struct gpio_v2_line_info *info, struct gpioline_info *v1)
{
    u64 f = info->flags;
    v1->line_offset = info->offset;
    memcpy(v1->name, info->name, sizeof(v1->name));
    memcpy(v1->consumer, info->consumer, sizeof(v1->consumer));
    v1->flags = 0;
    if (f & GPIO_V2_LINE_FLAG_USED) v1->flags |= GPIOLINE_FLAG_KERNEL;
    if (f & GPIO_V2_LINE_FLAG_OUTPUT) v1->flags |= GPIOLINE_FLAG_IS_OUT;
    if (f & GPIO_V2_LINE_FLAG_ACTIVE_LOW) v1->flags |= GPIOLINE_FLAG_ACTIVE_LOW;
    if (f & GPIO_V2_LINE_FLAG_OPEN_DRAIN) v1->flags |= GPIOLINE_FLAG_OPEN_DRAIN;
    if (f & GPIO_V2_LINE_FLAG_OPEN_SOURCE) v1->flags |= GPIOLINE_FLAG_OPEN_SOURCE;
    if (f & GPIO_V2_LINE_FLAG_BIAS_PULL_UP) v1->flags |= GPIOLINE_FLAG_BIAS_PULL_UP;
    if (f & GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN) v1->flags |= GPIOLINE_FLAG_BIAS_PULL_DOWN;
    if (f & GPIO_V2_LINE_FLAG_BIAS_DISABLED) v1->flags |= GPIOLINE_FLAG_BIAS_DISABLE;
}

static int linehandle_create(struct gpio_device *gdev, unsigned int cmd, void __user *ip)
{
    struct gpio_v2_line_request req = {};
    int __user *ufd;
    int ret;
    if (cmd == GPIO_GET_LINEHANDLE_IOCTL) {
        struct gpiohandle_request v1;
        if (copy_from_user(&v1, ip, sizeof(v1))) return -EFAULT;
        if (!v1.lines || v1.lines > GPIOHANDLES_MAX) return -EINVAL;
        req.num_lines = v1.lines;
        memcpy(req.offsets, v1.lineoffsets, sizeof(req.offsets));
        memcpy(req.consumer, v1.consumer_label, sizeof(req.consumer));
        ret = linehandle_config(&req.config, v1.flags, v1.default_values, v1.lines);
        ufd = &((struct gpiohandle_request __user *)ip)->fd;
    } else {
        struct gpioevent_request v1;
        if (copy_from_user(&v1, ip, sizeof(v1))) return -EFAULT;
        if (v1.eventflags & ~GPIOEVENT_REQUEST_BOTH_EDGES) return -EINVAL;
        req.num_lines = 1;
        req.offsets[0] = v1.lineoffset;
        memcpy(req.consumer, v1.consumer_label, sizeof(req.consumer));
        ret = linehandle_config(&req.config, v1.handleflags | GPIOHANDLE_REQUEST_INPUT, NULL, 1);
        if (v1.eventflags & GPIOEVENT_REQUEST_RISING_EDGE)
            req.config.flags |= GPIO_V2_LINE_FLAG_EDGE_RISING;
        if (v1.eventflags & GPIOEVENT_REQUEST_FALLING_EDGE)
            req.config.flags |= GPIO_V2_LINE_FLAG_EDGE_FALLING;
        ufd = &((struct gpioevent_request __user *)ip)->fd;
    }
    return ret ?: linereq_create(gdev, &req, cmd, ufd);
}
#endif

static int lineinfo_get(struct gpio_chardev_data *cdev, void __user *ip, unsigned int version, bool watch)
{
    struct gpio_v2_line_info info;
    u32 offset;
    unsigned long flags;
    int ret = 0;
#ifdef CONFIG_GPIO_CDEV_V1
    struct gpioline_info v1;
    if (version == 1) {
        if (copy_from_user(&v1, ip, sizeof(v1))) return -EFAULT;
        offset = v1.line_offset;
    } else
#endif
    {
        if (copy_from_user(&info, ip, sizeof(info))) return -EFAULT;
        if (memchr_inv(info.padding, 0, sizeof(info.padding))) return -EINVAL;
        offset = info.offset;
    }
    struct gpio_desc *desc = gpio_device_get_desc(cdev->gdev, offset);
    if (IS_ERR(desc)) return PTR_ERR(desc);
    if (watch) {
        spin_lock_irqsave(&cdev->lock, flags);
        if (cdev->watch_abi_version && cdev->watch_abi_version != version) ret = -EPERM;
        else if (test_and_set_bit(offset, cdev->watched_lines)) ret = -EBUSY;
        else cdev->watch_abi_version = version;
        spin_unlock_irqrestore(&cdev->lock, flags);
        if (ret) return ret;
    }
    gpio_desc_to_lineinfo(desc, &info);
#ifdef CONFIG_GPIO_CDEV_V1
    if (version == 1) {
        gpio_v2_line_info_to_v1(&info, &v1);
        if (copy_to_user(ip, &v1, sizeof(v1))) ret = -EFAULT;
    } else
#endif
    if (copy_to_user(ip, &info, sizeof(info))) ret = -EFAULT;
    if (ret && watch) clear_bit(offset, cdev->watched_lines);
    return ret;
}

static long gpio_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct gpio_chardev_data *cdev = file->private_data;
    struct gpio_device *gdev = cdev->gdev;
    void __user *ip = (void __user *)arg;
    int idx = srcu_read_lock(&gdev->srcu);
    int ret = -ENODEV;
    if (gpio_device_gone(gdev)) goto out;
    switch (cmd) {
    case GPIO_GET_CHIPINFO_IOCTL: {
        struct gpiochip_info info = { .lines = gdev->ngpio };
        strscpy(info.name, dev_name(&gdev->dev), sizeof(info.name));
        strscpy(info.label, gdev->label, sizeof(info.label));
        ret = copy_to_user(ip, &info, sizeof(info)) ? -EFAULT : 0;
        break;
    }
    case GPIO_V2_GET_LINEINFO_IOCTL:
    case GPIO_V2_GET_LINEINFO_WATCH_IOCTL:
        ret = lineinfo_get(cdev, ip, 2, cmd == GPIO_V2_GET_LINEINFO_WATCH_IOCTL);
        break;
    case GPIO_GET_LINEINFO_UNWATCH_IOCTL: {
        u32 offset;
        if (copy_from_user(&offset, ip, sizeof(offset))) ret = -EFAULT;
        else if (offset >= gdev->ngpio) ret = -EINVAL;
        else ret = test_and_clear_bit(offset, cdev->watched_lines) ? 0 : -EBUSY;
        break;
    }
    case GPIO_V2_GET_LINE_IOCTL: {
        struct gpio_v2_line_request req;
        if (copy_from_user(&req, ip, sizeof(req))) ret = -EFAULT;
        else ret = linereq_create(gdev, &req, cmd, &((struct gpio_v2_line_request __user *)ip)->fd);
        break;
    }
#ifdef CONFIG_GPIO_CDEV_V1
    case GPIO_GET_LINEINFO_IOCTL:
    case GPIO_GET_LINEINFO_WATCH_IOCTL:
        ret = lineinfo_get(cdev, ip, 1, cmd == GPIO_GET_LINEINFO_WATCH_IOCTL);
        break;
    case GPIO_GET_LINEHANDLE_IOCTL:
    case GPIO_GET_LINEEVENT_IOCTL:
        ret = linehandle_create(gdev, cmd, ip);
        break;
#endif
    default:
        ret = -EINVAL;
    }
out:
    srcu_read_unlock(&gdev->srcu, idx);
    return ret;
}

static int lineinfo_changed_notify(struct notifier_block *nb, unsigned long action, void *data)
{
    struct gpio_chardev_data *cdev = container_of(nb, struct gpio_chardev_data, lineinfo_changed_nb);
    struct gpio_desc *desc = data;
    if (!test_bit(gpio_chip_hwgpio(desc), cdev->watched_lines)) return NOTIFY_DONE;
    struct gpio_v2_line_info_changed event = { .timestamp_ns = ktime_get_ns(), .event_type = action };
    gpio_desc_to_lineinfo(desc, &event.info);
    if (kfifo_in_spinlocked(&cdev->events, &event, 1, &cdev->lock))
        wake_up_interruptible(&cdev->wait);
    return NOTIFY_OK;
}

static int gpio_device_unregistered_notify(struct notifier_block *nb, unsigned long action, void *data)
{
    struct gpio_chardev_data *cdev = container_of(nb, struct gpio_chardev_data, device_unregistered_nb);
    (void)action;
    (void)data;
    wake_up_interruptible(&cdev->wait);
    return NOTIFY_OK;
}

static __poll_t lineinfo_watch_poll(struct file *file, poll_table *pt)
{
    struct gpio_chardev_data *cdev = file->private_data;
    poll_wait(file, &cdev->wait, pt);
    if (gpio_device_gone(cdev->gdev)) return POLLERR | POLLHUP;
    return kfifo_is_empty(&cdev->events) ? 0 : POLLIN | POLLRDNORM;
}

static ssize_t lineinfo_watch_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    struct gpio_chardev_data *cdev = file->private_data;
    struct gpio_v2_line_info_changed event;
    ssize_t done = 0;
    (void)pos;
#ifndef CONFIG_GPIO_CDEV_V1
    if (count < sizeof(event)) return -EINVAL;
#endif
    for (;;) {
        if (gpio_device_gone(cdev->gdev)) return done ?: -ENODEV;
        if (kfifo_is_empty(&cdev->events)) {
            if (done) return done;
            if (file->f_flags & O_NONBLOCK) return -EAGAIN;
            int ret = wait_event_interruptible(cdev->wait,
                !kfifo_is_empty(&cdev->events) || gpio_device_gone(cdev->gdev));
            if (ret) return ret;
            continue;
        }
        size_t size = sizeof(event);
#ifdef CONFIG_GPIO_CDEV_V1
        if (READ_ONCE(cdev->watch_abi_version) == 1) size = sizeof(struct gpioline_info_changed);
#endif
        if (count < size) return done ?: -EINVAL;
        if (!kfifo_out_spinlocked(&cdev->events, &event, 1, &cdev->lock)) continue;
#ifdef CONFIG_GPIO_CDEV_V1
        if (size == sizeof(struct gpioline_info_changed)) {
            struct gpioline_info_changed v1 = { .timestamp = event.timestamp_ns, .event_type = event.event_type };
            gpio_v2_line_info_to_v1(&event.info, &v1.info);
            if (copy_to_user(buf + done, &v1, size)) return -EFAULT;
        } else
#endif
        if (copy_to_user(buf + done, &event, size)) return -EFAULT;
        done += size;
        count -= size;
    }
}

static int gpio_chrdev_release(struct inode *inode, struct file *file)
{
    struct gpio_chardev_data *cdev = file->private_data;
    (void)inode;
    blocking_notifier_chain_unregister(&cdev->gdev->device_notifier, &cdev->device_unregistered_nb);
    blocking_notifier_chain_unregister(&cdev->gdev->line_state_notifier, &cdev->lineinfo_changed_nb);
    gpio_device_put(cdev->gdev);
    kfree(cdev);
    return 0;
}

static int gpio_chrdev_open(struct inode *inode, struct file *file)
{
    struct gpio_device *gdev = container_of(inode->i_cdev, struct gpio_device, chrdev);
    struct gpio_chardev_data *cdev;
    int idx = srcu_read_lock(&gdev->srcu);
    int ret = -ENODEV;
    if (gpio_device_gone(gdev)) goto out;
    ret = -ENOMEM;
    cdev = kzalloc(sizeof(*cdev) + BITS_TO_LONGS(gdev->ngpio) * sizeof(unsigned long), GFP_KERNEL);
    if (!cdev) goto out;
    cdev->gdev = gpio_device_get(gdev);
    init_waitqueue_head(&cdev->wait);
    spin_lock_init(&cdev->lock);
    INIT_KFIFO(cdev->events);
    cdev->lineinfo_changed_nb.notifier_call = lineinfo_changed_notify;
    cdev->device_unregistered_nb.notifier_call = gpio_device_unregistered_notify;
    ret = blocking_notifier_chain_register(&gdev->line_state_notifier, &cdev->lineinfo_changed_nb);
    if (!ret) ret = blocking_notifier_chain_register(&gdev->device_notifier, &cdev->device_unregistered_nb);
    file->private_data = cdev;
    if (!ret) ret = nonseekable_open(inode, file);
    if (ret) gpio_chrdev_release(inode, file);
out:
    srcu_read_unlock(&gdev->srcu, idx);
    return ret;
}

static const struct file_operations gpio_fileops = {
    .owner = THIS_MODULE,
    .open = gpio_chrdev_open,
    .release = gpio_chrdev_release,
    .unlocked_ioctl = gpio_ioctl,
    .read = lineinfo_watch_read,
    .poll = lineinfo_watch_poll,
};

int gpiolib_cdev_register(struct gpio_device *gdev, dev_t devt)
{
    cdev_init(&gdev->chrdev, &gpio_fileops);
    gdev->chrdev.owner = THIS_MODULE;
    gdev->dev.devt = MKDEV(MAJOR(devt), gdev->id);
    return cdev_device_add(&gdev->chrdev, &gdev->dev);
}

void gpiolib_cdev_unregister(struct gpio_device *gdev)
{
    cdev_device_del(&gdev->chrdev, &gdev->dev);
    blocking_notifier_call_chain(&gdev->device_notifier, 0, NULL);
}
