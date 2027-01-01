/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/array_size.h>
#include <linux/mm_types.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/input/mt.h>
#include <linux/major.h>
#include <linux/rculist.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include "input.h"

#define INPUT_FIRST_DYNAMIC_DEV 256
#define INPUT_MAX_CHAR_DEVICES 1024

static LIST_HEAD(input_dev_list);
static LIST_HEAD(input_handler_list);
static DEFINE_MUTEX(input_mutex);
static DEFINE_IDA(input_ida);

static char *input_devnode(const struct device *dev, umode_t *mode)
{
    (void)mode;
    return kasprintf(GFP_KERNEL, "input/%s", dev_name(dev));
}

const struct class input_class = {
    .name = "input",
    .devnode = input_devnode,
};
EXPORT_SYMBOL_GPL(input_class);

/** @brief Reserve an input minor, using the legacy range first when supplied. */
int input_get_new_minor(int legacy_base, unsigned int legacy_num, bool allow_dynamic)
{
    if (legacy_base >= 0) {
        int id = legacy_num ? ida_alloc_range(&input_ida, legacy_base,
                                              legacy_base + legacy_num - 1, GFP_KERNEL) : -ENOSPC;
        if (id >= 0 || !allow_dynamic) return id;
    }
    return ida_alloc_range(&input_ida, INPUT_FIRST_DYNAMIC_DEV,
                           INPUT_MAX_CHAR_DEVICES - 1, GFP_KERNEL);
}
EXPORT_SYMBOL(input_get_new_minor);

void input_free_minor(unsigned int minor)
{
    ida_free(&input_ida, minor);
}
EXPORT_SYMBOL(input_free_minor);

static int __init input_init(void)
{
    int err = class_register(&input_class);
    if (err) return err;
    err = register_chrdev_region(MKDEV(INPUT_MAJOR, 0), INPUT_MAX_CHAR_DEVICES, "input");
    if (err) class_unregister(&input_class);
    return err;
}
subsys_initcall(input_init);

static void input_dev_release(struct device *device)
{
    struct input_dev *dev = to_input_dev(device);
    input_mt_destroy_slots(dev);
    kfree(dev->absinfo);
    kfree(dev->vals);
    kfree(dev);
}

static const struct input_capability {
    const char *name;
    const char *property;
    unsigned int type;
    char alias_prefix;
} input_capabilities[] = {
    { "ev",  "EV=",  EV_SYN, 'e' },
    { "key", "KEY=", EV_KEY, 'k' },
    { "rel", "REL=", EV_REL, 'r' },
    { "abs", "ABS=", EV_ABS, 'a' },
    { "msc", "MSC=", EV_MSC, 'm' },
    { "led", "LED=", EV_LED, 'l' },
    { "snd", "SND=", EV_SND, 's' },
    { "ff",  "FF=",  EV_FF,  'f' },
    { "sw",  "SW=",  EV_SW,  'w' },
};

static const unsigned long *input_bits(const struct input_dev *dev, unsigned int type,
                                        unsigned int *count)
{
#define INPUT_BITS(member, n) do { *count = (n); return dev->member; } while (0)
    switch (type) {
    case EV_SYN: INPUT_BITS(evbit, EV_CNT);
    case EV_KEY: INPUT_BITS(keybit, KEY_CNT);
    case EV_REL: INPUT_BITS(relbit, REL_CNT);
    case EV_ABS: INPUT_BITS(absbit, ABS_CNT);
    case EV_MSC: INPUT_BITS(mscbit, MSC_CNT);
    case EV_LED: INPUT_BITS(ledbit, LED_CNT);
    case EV_SND: INPUT_BITS(sndbit, SND_CNT);
    case EV_FF: INPUT_BITS(ffbit, FF_CNT);
    case EV_SW: INPUT_BITS(swbit, SW_CNT);
    default: INPUT_BITS(propbit, INPUT_PROP_CNT);
    }
#undef INPUT_BITS
}

static int input_print_bitmap(char *buf, const struct input_dev *input, unsigned int type)
{
    unsigned int count;
    const unsigned long *bits = input_bits(input, type, &count);
    unsigned int n = BITS_TO_LONGS(count);
    while (n > 1 && !bits[n - 1])
        --n;
    int pos = 0;
    while (n > 0) {
        --n;
        pos += sysfs_emit_at(buf, pos, "%s%lx", pos ? " " : "", bits[n]);
    }
    return pos;
}

static int input_print_modalias(char *buf, const struct input_dev *input)
{
    const struct input_id *id = &input->id;
    int pos = sysfs_emit(buf, "input:b%04Xv%04Xp%04Xe%04X-",
                         id->bustype, id->vendor, id->product, id->version);
    for (unsigned int i = 0; i < ARRAY_SIZE(input_capabilities); ++i) {
        const struct input_capability *cap = &input_capabilities[i];
        unsigned int count;
        const unsigned long *bits = input_bits(input, cap->type, &count);
        pos += sysfs_emit_at(buf, pos, "%c", cap->alias_prefix);
        unsigned int code = cap->type == EV_KEY ? KEY_MIN_INTERESTING : 0;
        for (; code < count; ++code)
            if (test_bit(code, bits))
                pos += sysfs_emit_at(buf, pos, "%X,", code);
    }
    return pos;
}

#define INPUT_STRING_ATTR(member)                                              \
    static ssize_t member##_show(struct device *dev, struct device_attribute *attr, char *buf) \
    {                                                                          \
        (void)attr;                                                            \
        const char *value = to_input_dev(dev)->member;                          \
        return sysfs_emit(buf, "%s\n", value ? value : "");                     \
    }                                                                          \
    static DEVICE_ATTR_RO(member)

INPUT_STRING_ATTR(name);
INPUT_STRING_ATTR(phys);
INPUT_STRING_ATTR(uniq);

#define INPUT_ID_ATTR(member)                                                  \
    static ssize_t member##_show(struct device *dev, struct device_attribute *attr, char *buf) \
    {                                                                          \
        (void)attr;                                                            \
        return sysfs_emit(buf, "%04x\n", to_input_dev(dev)->id.member);         \
    }                                                                          \
    static DEVICE_ATTR_RO(member)

INPUT_ID_ATTR(bustype);
INPUT_ID_ATTR(vendor);
INPUT_ID_ATTR(product);
INPUT_ID_ATTR(version);

static ssize_t modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    int len = input_print_modalias(buf, to_input_dev(dev));
    return len + sysfs_emit_at(buf, len, "\n");
}
static DEVICE_ATTR_RO(modalias);

#define INPUT_BITMAP_ATTR(member, type)                                        \
    static ssize_t member##_show(struct device *dev, struct device_attribute *attr, char *buf) \
    {                                                                          \
        (void)attr;                                                            \
        int len = input_print_bitmap(buf, to_input_dev(dev), type);              \
        return len + sysfs_emit_at(buf, len, "\n");                             \
    }                                                                          \
    static DEVICE_ATTR_RO(member)

INPUT_BITMAP_ATTR(properties, EV_CNT);
INPUT_BITMAP_ATTR(ev, EV_SYN);
INPUT_BITMAP_ATTR(key, EV_KEY);
INPUT_BITMAP_ATTR(rel, EV_REL);
INPUT_BITMAP_ATTR(abs, EV_ABS);
INPUT_BITMAP_ATTR(msc, EV_MSC);
INPUT_BITMAP_ATTR(led, EV_LED);
INPUT_BITMAP_ATTR(snd, EV_SND);
INPUT_BITMAP_ATTR(ff, EV_FF);
INPUT_BITMAP_ATTR(sw, EV_SW);

static struct attribute *input_dev_attrs[] = {
    &dev_attr_name.attr, &dev_attr_phys.attr, &dev_attr_uniq.attr, &dev_attr_properties.attr,
    &dev_attr_modalias.attr, NULL,
};
static struct attribute *input_id_attrs[] = {
    &dev_attr_bustype.attr, &dev_attr_vendor.attr, &dev_attr_product.attr,
    &dev_attr_version.attr, NULL,
};
static struct attribute *input_caps_attrs[] = {
    &dev_attr_ev.attr, &dev_attr_key.attr, &dev_attr_rel.attr,
    &dev_attr_abs.attr, &dev_attr_msc.attr, &dev_attr_led.attr,
    &dev_attr_snd.attr, &dev_attr_ff.attr, &dev_attr_sw.attr, NULL,
};

static const struct attribute_group input_dev_group = { .attrs = input_dev_attrs };
static const struct attribute_group input_id_group = { .name = "id", .attrs = input_id_attrs };
static const struct attribute_group input_caps_group = { .name = "capabilities", .attrs = input_caps_attrs };
static const struct attribute_group *input_dev_attr_groups[] = {
    &input_dev_group, &input_id_group, &input_caps_group, NULL,
};

static int input_dev_uevent(const struct device *device, struct kobj_uevent_env *env)
{
    const struct input_dev *input = to_input_dev(device);
    const struct input_id *id = &input->id;
    int ret = add_uevent_var(env, "PRODUCT=%x/%x/%x/%x",
                             id->bustype, id->vendor, id->product, id->version);
    if (!ret && input->name) ret = add_uevent_var(env, "NAME=\"%s\"", input->name);
    if (!ret && input->phys) ret = add_uevent_var(env, "PHYS=\"%s\"", input->phys);
    if (!ret && input->uniq) ret = add_uevent_var(env, "UNIQ=\"%s\"", input->uniq);
    if (ret)
        return ret;
    char *buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;
    input_print_bitmap(buf, input, EV_CNT);
    ret = add_uevent_var(env, "PROP=%s", buf);
    for (unsigned int i = 0; !ret && i < ARRAY_SIZE(input_capabilities); ++i) {
        const struct input_capability *cap = &input_capabilities[i];
        if (!test_bit(cap->type, input->evbit))
            continue;
        input_print_bitmap(buf, input, cap->type);
        ret = add_uevent_var(env, "%s%s", cap->property, buf);
    }
    if (!ret) {
        input_print_modalias(buf, input);
        ret = add_uevent_var(env, "MODALIAS=%s", buf);
    }
    kfree(buf);
    return ret;
}

static const struct device_type input_dev_type = {
    .groups = input_dev_attr_groups, .release = input_dev_release, .uevent = input_dev_uevent,
};

/** @brief Allocate the input object, assigning its stable inputN name before registration. */
struct input_dev *input_allocate_device(void)
{
    static unsigned int instance;
    struct input_dev *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev) return NULL;
    dev->max_vals = 10;
    dev->vals = kcalloc(dev->max_vals, sizeof(*dev->vals), GFP_KERNEL);
    if (!dev->vals) {
        kfree(dev);
        return NULL;
    }
    timer_setup(&dev->timer, NULL, 0);
    mutex_init(&dev->mutex);
    spin_lock_init(&dev->event_lock);
    INIT_LIST_HEAD(&dev->h_list);
    INIT_LIST_HEAD(&dev->node);
    device_initialize(&dev->dev);
    dev->dev.class = &input_class;
    dev->dev.type = &input_dev_type;
    if (dev_set_name(&dev->dev, "input%u", __atomic_fetch_add(&instance, 1, __ATOMIC_RELAXED))) {
        input_put_device(dev);
        return NULL;
    }
    return dev;
}
EXPORT_SYMBOL(input_allocate_device);

static void devm_input_device_release(void *data)
{
    input_put_device(data);
}

/** @brief Tie the initial device reference to the parent's resource lifetime. */
struct input_dev *devm_input_allocate_device(struct device *parent)
{
    struct input_dev *dev = input_allocate_device();
    if (!dev) return NULL;
    dev->dev.parent = parent;
    dev->devres_managed = true;
    if (devm_add_action_or_reset(parent, devm_input_device_release, dev)) return NULL;
    return dev;
}
EXPORT_SYMBOL(devm_input_allocate_device);

void input_free_device(struct input_dev *dev)
{
    if (dev && dev->devres_managed)
        devm_remove_action(dev->dev.parent, devm_input_device_release, dev);
    input_put_device(dev);
}
EXPORT_SYMBOL(input_free_device);

void input_alloc_absinfo(struct input_dev *dev)
{
    if (!dev->absinfo) dev->absinfo = kcalloc(ABS_CNT, sizeof(*dev->absinfo), GFP_KERNEL);
}
EXPORT_SYMBOL(input_alloc_absinfo);

void input_set_capability(struct input_dev *dev, unsigned int type, unsigned int code)
{
    unsigned long *bits;
    unsigned int count;
    switch (type) {
    case EV_KEY: bits = dev->keybit; count = KEY_CNT; break;
    case EV_ABS:
        input_alloc_absinfo(dev);
        if (!dev->absinfo) return;
        bits = dev->absbit;
        count = ABS_CNT;
        break;
    case EV_REL: bits = dev->relbit; count = REL_CNT; break;
    case EV_MSC: bits = dev->mscbit; count = MSC_CNT; break;
    case EV_LED: bits = dev->ledbit; count = LED_CNT; break;
    case EV_SND: bits = dev->sndbit; count = SND_CNT; break;
    case EV_FF: bits = dev->ffbit; count = FF_CNT; break;
    case EV_SW: bits = dev->swbit; count = SW_CNT; break;
    case EV_PWR: case EV_REP: case EV_FF_STATUS:
        set_bit(type, dev->evbit);
        return;
    default: return;
    }
    if (code >= count) return;
    set_bit(code, bits);
    set_bit(type, dev->evbit);
}
EXPORT_SYMBOL(input_set_capability);

void input_set_abs_params(struct input_dev *dev, unsigned int axis, int min, int max,
                          int fuzz, int flat)
{
    if (axis >= ABS_CNT) return;
    input_set_capability(dev, EV_ABS, axis);
    if (!dev->absinfo) return;
    struct input_absinfo *info = &dev->absinfo[axis];
    info->minimum = min;
    info->maximum = max;
    info->fuzz = fuzz;
    info->flat = flat;
}
EXPORT_SYMBOL(input_set_abs_params);

void input_copy_abs(struct input_dev *dst, unsigned dst_axis,
                    const struct input_dev *src, unsigned src_axis)
{
    if (dst_axis >= ABS_CNT || src_axis >= ABS_CNT || !test_bit(src_axis, src->absbit)) return;
    input_set_capability(dst, EV_ABS, dst_axis);
    if (dst->absinfo && src->absinfo) dst->absinfo[dst_axis] = src->absinfo[src_axis];
}
EXPORT_SYMBOL(input_copy_abs);

void input_set_timestamp(struct input_dev *dev, ktime_t timestamp)
{
    ktime_t offset = timestamp - ktime_get();
    dev->timestamp[INPUT_CLK_MONO] = timestamp;
    dev->timestamp[INPUT_CLK_REAL] = ktime_get_real() + offset;
    dev->timestamp[INPUT_CLK_BOOT] = ktime_get_boottime() + offset;
}
EXPORT_SYMBOL(input_set_timestamp);

ktime_t *input_get_timestamp(struct input_dev *dev)
{
    if (!dev->timestamp[INPUT_CLK_MONO]) input_set_timestamp(dev, ktime_get());
    return dev->timestamp;
}
EXPORT_SYMBOL(input_get_timestamp);

static unsigned int input_handle_events_default(struct input_handle *handle,
                                                struct input_value *vals, unsigned int count)
{
    if (handle->handler->event)
        for (unsigned int i = 0; i < count; ++i)
            handle->handler->event(handle, vals[i].type, vals[i].code, vals[i].value);
    return count;
}

static unsigned int input_handle_events_filter(struct input_handle *handle,
                                               struct input_value *vals, unsigned int count)
{
    unsigned int out = 0;
    for (unsigned int i = 0; i < count; ++i)
        if (!handle->handler->filter(handle, vals[i].type, vals[i].code, vals[i].value))
            vals[out++] = vals[i];
    return out;
}

/* The event lock protects both the handle list and the packet. Filters can
 * remove individual values before later handles receive the same packet. */
static void input_pass_values(struct input_dev *dev, struct input_value *vals, unsigned int count)
{
    struct input_handle *handle = dev->grab;
    if (handle) {
        count = handle->handle_events(handle, vals, count);
    } else {
        list_for_each_entry(handle, &dev->h_list, d_node) {
            if (handle->open) count = handle->handle_events(handle, vals, count);
            if (!count) return;
        }
    }

    if (!dev->timer.function || !test_bit(EV_REP, dev->evbit)) return;
    for (unsigned int i = 0; i < count; ++i) {
        if (vals[i].type != EV_KEY || vals[i].value == 2) continue;
        if (!vals[i].value) {
            timer_delete(&dev->timer);
        } else if (dev->rep[REP_DELAY] && dev->rep[REP_PERIOD]) {
            dev->repeat_key = vals[i].code;
            mod_timer(&dev->timer, jiffies + msecs_to_jiffies(dev->rep[REP_DELAY]));
        }
    }
}

static int input_defuzz_abs_event(int value, int old, int fuzz)
{
    s64 delta = (s64)value - old;
    if (delta < 0) delta = -delta;
    if (delta < fuzz / 2) return old;
    if (delta < fuzz) return (3LL * old + value) / 4;
    if (delta < 2LL * fuzz) return ((s64)old + value) / 2;
    return value;
}

static bool input_handle_abs_event(struct input_dev *dev, unsigned int code, int *value)
{
    if (code >= ABS_CNT || !test_bit(code, dev->absbit) || !dev->absinfo) return false;
    struct input_mt *mt = dev->mt;
    if (code == ABS_MT_SLOT) {
        if (mt && *value >= 0 && *value < mt->num_slots) mt->slot = *value;
        return false;
    }
    int *old = &dev->absinfo[code].value;
    if (input_is_mt_value(code)) {
        if (!mt) return true; /* Type A has no persistent per-contact state. */
        old = &mt->slots[mt->slot].abs[code - ABS_MT_FIRST];
    }
    *value = input_defuzz_abs_event(*value, *old, dev->absinfo[code].fuzz);
    if (*old == *value) return false;
    *old = *value;
    if (input_is_mt_value(code) && mt->slot != dev->absinfo[ABS_MT_SLOT].value) {
        dev->absinfo[ABS_MT_SLOT].value = mt->slot;
        if (dev->vals)
            dev->vals[dev->num_vals++] = (struct input_value){EV_ABS, ABS_MT_SLOT, mt->slot};
    }
    return true;
}

/** @brief Update input state and deliver complete packets under the event lock. */
void input_handle_event(struct input_dev *dev, unsigned type, unsigned code, int value)
{
    bool output = false;
    if (type >= EV_CNT || dev->inhibited || !test_bit(type, dev->evbit)) return;
    switch (type) {
    case EV_SYN:
        if (code == SYN_CONFIG) output = true;
        else if (code != SYN_REPORT && code != SYN_MT_REPORT) return;
        break;
    case EV_REL:
        if (!value || code >= REL_CNT || !test_bit(code, dev->relbit)) return;
        break;
    case EV_KEY:
        if (code >= KEY_CNT || !test_bit(code, dev->keybit)) return;
        if (value != 2) {
            if (test_bit(code, dev->key) == !!value) return;
            assign_bit(code, dev->key, value);
        }
        break;
    case EV_SW:
        if (code >= SW_CNT || !test_bit(code, dev->swbit) || test_bit(code, dev->sw) == !!value)
            return;
        assign_bit(code, dev->sw, value);
        break;
    case EV_ABS:
        if (!input_handle_abs_event(dev, code, &value)) return;
        break;
    case EV_LED:
        if (code >= LED_CNT || !test_bit(code, dev->ledbit) || test_bit(code, dev->led) == !!value)
            return;
        assign_bit(code, dev->led, value);
        output = true;
        break;
    case EV_SND:
        if (code >= SND_CNT || !test_bit(code, dev->sndbit)) return;
        assign_bit(code, dev->snd, value);
        output = true;
        break;
    case EV_MSC:
        if (code >= MSC_CNT || !test_bit(code, dev->mscbit)) return;
        output = true;
        break;
    case EV_REP:
        if (code >= REP_CNT || value < 0 || value == dev->rep[code]) return;
        dev->rep[code] = value;
        output = true;
        break;
    case EV_FF:
        if (value < 0) return;
        output = true;
        break;
    case EV_PWR:
        output = true;
        break;
    default: return;
    }
    if ((type == EV_KEY && value == 1 && code < BTN_MISC) ||
        (type == EV_SW && code == SW_LID && !value))
        pm_system_wakeup();
    if (output && dev->event) dev->event(dev, type, code, value);
    if (!dev->vals) return;
    dev->vals[dev->num_vals++] = (struct input_value){type, code, value};
    if (type == EV_SYN && code == SYN_REPORT) {
        if (dev->num_vals > 1) input_pass_values(dev, dev->vals, dev->num_vals);
        dev->num_vals = 0;
        dev->timestamp[INPUT_CLK_MONO] = 0;
    } else if (dev->num_vals >= dev->max_vals - 2) {
        /* Leave room for a pending slot selection and the terminating sync. */
        dev->vals[dev->num_vals++] = (struct input_value){EV_SYN, SYN_REPORT, 1};
        input_pass_values(dev, dev->vals, dev->num_vals);
        dev->num_vals = 0;
    }
}

void input_event(struct input_dev *dev, unsigned type, unsigned code, int value)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    input_handle_event(dev, type, code, value);
    spin_unlock_irqrestore(&dev->event_lock, flags);
}
EXPORT_SYMBOL(input_event);

void input_inject_event(struct input_handle *handle, unsigned type, unsigned code, int value)
{
    struct input_dev *dev = handle->dev;
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    if (!dev->grab || dev->grab == handle) input_handle_event(dev, type, code, value);
    spin_unlock_irqrestore(&dev->event_lock, flags);
}
EXPORT_SYMBOL(input_inject_event);

static void input_repeat_key(struct timer_list *timer)
{
    struct input_dev *dev = from_timer(dev, timer, timer);
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    if (!dev->inhibited && test_bit(dev->repeat_key, dev->key) &&
        test_bit(dev->repeat_key, dev->keybit)) {
        input_set_timestamp(dev, ktime_get());
        input_handle_event(dev, EV_KEY, dev->repeat_key, 2);
        input_handle_event(dev, EV_SYN, SYN_REPORT, 1);
        if (dev->rep[REP_PERIOD])
            mod_timer(timer, jiffies + msecs_to_jiffies(dev->rep[REP_PERIOD]));
    }
    spin_unlock_irqrestore(&dev->event_lock, flags);
}

void input_enable_softrepeat(struct input_dev *dev, int delay, int period)
{
    dev->timer.function = input_repeat_key;
    dev->rep[REP_DELAY] = delay;
    dev->rep[REP_PERIOD] = period;
}
EXPORT_SYMBOL(input_enable_softrepeat);

bool input_device_enabled(struct input_dev *dev)
{
    return dev->users && !dev->inhibited;
}
EXPORT_SYMBOL_GPL(input_device_enabled);

int input_register_handle(struct input_handle *handle)
{
    struct input_dev *dev = handle->dev;
    struct input_handler *handler = handle->handler;
    unsigned long flags;
    int err = mutex_lock_interruptible(&dev->mutex);
    if (err) return err;
    handle->handle_events = handler->filter ? input_handle_events_filter :
                            handler->events ? handler->events : input_handle_events_default;
    spin_lock_irqsave(&dev->event_lock, flags);
    if (handler->filter) list_add(&handle->d_node, &dev->h_list);
    else list_add_tail(&handle->d_node, &dev->h_list);
    spin_unlock_irqrestore(&dev->event_lock, flags);
    mutex_unlock(&dev->mutex);
    list_add_tail_rcu(&handle->h_node, &handler->h_list);
    if (handler->start) handler->start(handle);
    return 0;
}
EXPORT_SYMBOL(input_register_handle);

void input_unregister_handle(struct input_handle *handle)
{
    struct input_dev *dev = handle->dev;
    unsigned long flags;
    list_del_rcu(&handle->h_node);
    mutex_lock(&dev->mutex);
    spin_lock_irqsave(&dev->event_lock, flags);
    list_del_init(&handle->d_node);
    spin_unlock_irqrestore(&dev->event_lock, flags);
    mutex_unlock(&dev->mutex);
    synchronize_rcu();
}
EXPORT_SYMBOL(input_unregister_handle);

int input_handler_for_each_handle(struct input_handler *handler, void *data,
                                  int (*fn)(struct input_handle *, void *))
{
    struct input_handle *handle;
    int err = 0;
    rcu_read_lock();
    list_for_each_entry_rcu(handle, &handler->h_list, h_node) {
        err = fn(handle, data);
        if (err) break;
    }
    rcu_read_unlock();
    return err;
}
EXPORT_SYMBOL(input_handler_for_each_handle);

int input_grab_device(struct input_handle *handle)
{
    struct input_dev *dev = handle->dev;
    unsigned long flags;
    int err = mutex_lock_interruptible(&dev->mutex);
    if (err) return err;
    spin_lock_irqsave(&dev->event_lock, flags);
    if (dev->grab) err = -EBUSY;
    else dev->grab = handle;
    spin_unlock_irqrestore(&dev->event_lock, flags);
    mutex_unlock(&dev->mutex);
    return err;
}
EXPORT_SYMBOL(input_grab_device);

static void __input_release_device(struct input_handle *handle)
{
    struct input_dev *dev = handle->dev;
    unsigned long flags;
    if (dev->grab != handle) return;
    spin_lock_irqsave(&dev->event_lock, flags);
    dev->grab = NULL;
    spin_unlock_irqrestore(&dev->event_lock, flags);
    list_for_each_entry(handle, &dev->h_list, d_node)
        if (handle->open && handle->handler->start) handle->handler->start(handle);
}

void input_release_device(struct input_handle *handle)
{
    mutex_lock(&handle->dev->mutex);
    __input_release_device(handle);
    mutex_unlock(&handle->dev->mutex);
}
EXPORT_SYMBOL(input_release_device);

/** @brief Activate the hardware on the first open and unwind both counters on failure. */
int input_open_device(struct input_handle *handle)
{
    struct input_dev *dev = handle->dev;
    unsigned long flags;
    int err = mutex_lock_interruptible(&dev->mutex);
    if (err) return err;
    if (dev->going_away) {
        err = -ENODEV;
    } else {
        spin_lock_irqsave(&dev->event_lock, flags);
        ++handle->open;
        spin_unlock_irqrestore(&dev->event_lock, flags);
        if (++dev->users == 1 && !dev->inhibited && dev->open) {
            err = dev->open(dev);
            if (err) {
                --dev->users;
                spin_lock_irqsave(&dev->event_lock, flags);
                --handle->open;
                spin_unlock_irqrestore(&dev->event_lock, flags);
            }
        }
    }
    mutex_unlock(&dev->mutex);
    return err;
}
EXPORT_SYMBOL(input_open_device);

int input_flush_device(struct input_handle *handle, struct file *file)
{
    struct input_dev *dev = handle->dev;
    int err = mutex_lock_interruptible(&dev->mutex);
    if (err) return err;
    if (dev->flush) err = dev->flush(dev, file);
    mutex_unlock(&dev->mutex);
    return err;
}
EXPORT_SYMBOL(input_flush_device);

void input_close_device(struct input_handle *handle)
{
    struct input_dev *dev = handle->dev;
    unsigned long flags;
    mutex_lock(&dev->mutex);
    __input_release_device(handle);
    if (dev->users && !--dev->users && !dev->inhibited && dev->close) dev->close(dev);
    spin_lock_irqsave(&dev->event_lock, flags);
    if (handle->open) --handle->open;
    spin_unlock_irqrestore(&dev->event_lock, flags);
    mutex_unlock(&dev->mutex);
}
EXPORT_SYMBOL(input_close_device);

static void input_dev_release_keys(struct input_dev *dev)
{
    for (unsigned int i = 0; i < KEY_CNT; ++i)
        if (test_bit(i, dev->key)) input_handle_event(dev, EV_KEY, i, 0);
    input_handle_event(dev, EV_SYN, SYN_REPORT, 1);
}

void input_reset_device(struct input_dev *dev)
{
    unsigned long flags;
    mutex_lock(&dev->mutex);
    spin_lock_irqsave(&dev->event_lock, flags);
    if (input_device_enabled(dev) && dev->event) {
        for (unsigned int i = 0; i < LED_CNT; ++i)
            if (test_bit(i, dev->ledbit)) dev->event(dev, EV_LED, i, test_bit(i, dev->led));
        for (unsigned int i = 0; i < SND_CNT; ++i)
            if (test_bit(i, dev->sndbit)) dev->event(dev, EV_SND, i, test_bit(i, dev->snd));
        if (test_bit(EV_REP, dev->evbit)) {
            dev->event(dev, EV_REP, REP_PERIOD, dev->rep[REP_PERIOD]);
            dev->event(dev, EV_REP, REP_DELAY, dev->rep[REP_DELAY]);
        }
    }
    input_dev_release_keys(dev);
    spin_unlock_irqrestore(&dev->event_lock, flags);
    mutex_unlock(&dev->mutex);
}
EXPORT_SYMBOL(input_reset_device);

int input_scancode_to_scalar(const struct input_keymap_entry *ke, unsigned int *scancode)
{
    if (ke->len != 1 && ke->len != 2 && ke->len != 4) return -EINVAL;
    *scancode = 0;
    memcpy(scancode, ke->scancode, ke->len);
    return 0;
}
EXPORT_SYMBOL(input_scancode_to_scalar);

static int input_keymap_index(struct input_dev *dev, const struct input_keymap_entry *ke,
                              unsigned int *index)
{
    if (!dev->keycode || (dev->keycodesize != 1 && dev->keycodesize != 2 &&
                          dev->keycodesize != 4)) return -EINVAL;
    if (ke->flags & INPUT_KEYMAP_BY_INDEX) *index = ke->index;
    else if (input_scancode_to_scalar(ke, index)) return -EINVAL;
    return *index < dev->keycodemax ? 0 : -EINVAL;
}

static unsigned int input_fetch_keycode(struct input_dev *dev, unsigned int index)
{
    unsigned int code = 0;
    memcpy(&code, (u8 *)dev->keycode + index * dev->keycodesize, dev->keycodesize);
    return code;
}

static int input_default_getkeycode(struct input_dev *dev, struct input_keymap_entry *ke)
{
    unsigned int index;
    int err = input_keymap_index(dev, ke, &index);
    if (err) return err;
    ke->index = index;
    ke->keycode = input_fetch_keycode(dev, index);
    ke->len = sizeof(index);
    memcpy(ke->scancode, &index, ke->len);
    return 0;
}

static int input_default_setkeycode(struct input_dev *dev, const struct input_keymap_entry *ke,
                                     unsigned int *old)
{
    unsigned int index;
    int err = input_keymap_index(dev, ke, &index);
    if (err) return err;
    if (dev->keycodesize < 4 && (ke->keycode >> (8 * dev->keycodesize))) return -EINVAL;
    *old = input_fetch_keycode(dev, index);
    memcpy((u8 *)dev->keycode + index * dev->keycodesize, &ke->keycode, dev->keycodesize);
    set_bit(ke->keycode, dev->keybit);
    if (*old < KEY_CNT) {
        for (unsigned int i = 0; i < dev->keycodemax; ++i)
            if (input_fetch_keycode(dev, i) == *old) return 0;
        clear_bit(*old, dev->keybit);
    }
    return 0;
}

int input_get_keycode(struct input_dev *dev, struct input_keymap_entry *ke)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    int err = dev->getkeycode(dev, ke);
    spin_unlock_irqrestore(&dev->event_lock, flags);
    return err;
}
EXPORT_SYMBOL(input_get_keycode);

int input_set_keycode(struct input_dev *dev, const struct input_keymap_entry *ke)
{
    unsigned long flags;
    unsigned int old;
    if (ke->keycode >= KEY_CNT) return -EINVAL;
    spin_lock_irqsave(&dev->event_lock, flags);
    int err = dev->setkeycode(dev, ke, &old);
    if (!err) {
        clear_bit(KEY_RESERVED, dev->keybit);
        if (old < KEY_CNT && !test_bit(old, dev->keybit) && test_and_clear_bit(old, dev->key)) {
            /* Release the old key even though its capability has gone away. */
            dev->vals[dev->num_vals++] = (struct input_value){EV_KEY, old, 0};
            input_handle_event(dev, EV_SYN, SYN_REPORT, 1);
        }
    }
    spin_unlock_irqrestore(&dev->event_lock, flags);
    return err;
}
EXPORT_SYMBOL(input_set_keycode);

bool input_match_device_id(const struct input_dev *dev, const struct input_device_id *id)
{
    if ((id->flags & INPUT_DEVICE_ID_MATCH_BUS) && dev->id.bustype != id->bustype) return false;
    if ((id->flags & INPUT_DEVICE_ID_MATCH_VENDOR) && dev->id.vendor != id->vendor) return false;
    if ((id->flags & INPUT_DEVICE_ID_MATCH_PRODUCT) && dev->id.product != id->product) return false;
    if ((id->flags & INPUT_DEVICE_ID_MATCH_VERSION) && dev->id.version != id->version) return false;
#define MATCH_CAPS(member, bits) bitmap_subset(id->member, dev->member, bits)
    return MATCH_CAPS(evbit, EV_MAX) && MATCH_CAPS(keybit, KEY_MAX) &&
           MATCH_CAPS(relbit, REL_MAX) && MATCH_CAPS(absbit, ABS_MAX) &&
           MATCH_CAPS(mscbit, MSC_MAX) && MATCH_CAPS(ledbit, LED_MAX) &&
           MATCH_CAPS(sndbit, SND_MAX) && MATCH_CAPS(ffbit, FF_MAX) &&
           MATCH_CAPS(swbit, SW_MAX) && MATCH_CAPS(propbit, INPUT_PROP_MAX);
#undef MATCH_CAPS
}
EXPORT_SYMBOL(input_match_device_id);

static void input_attach_handler(struct input_dev *dev, struct input_handler *handler)
{
    const struct input_device_id *id = handler->id_table;
    for (; id->flags || id->driver_info; ++id) {
        if (!input_match_device_id(dev, id)) continue;
        if (handler->match && !handler->match(handler, dev)) continue;
        handler->connect(handler, dev, id);
        break;
    }
}

int input_register_handler(struct input_handler *handler)
{
    struct input_dev *dev;
    if (!!handler->event + !!handler->events + !!handler->filter > 1 ||
        !handler->id_table || !handler->connect || !handler->disconnect) return -EINVAL;
    int err = mutex_lock_interruptible(&input_mutex);
    if (err) return err;
    INIT_LIST_HEAD(&handler->h_list);
    list_add_tail(&handler->node, &input_handler_list);
    list_for_each_entry(dev, &input_dev_list, node) input_attach_handler(dev, handler);
    mutex_unlock(&input_mutex);
    return 0;
}
EXPORT_SYMBOL(input_register_handler);

void input_unregister_handler(struct input_handler *handler)
{
    struct input_handle *handle, *next;
    mutex_lock(&input_mutex);
    list_for_each_entry_safe(handle, next, &handler->h_list, h_node) handler->disconnect(handle);
    list_del_init(&handler->node);
    mutex_unlock(&input_mutex);
}
EXPORT_SYMBOL(input_unregister_handler);

static unsigned int input_estimate_events_per_packet(struct input_dev *dev)
{
    unsigned int slots = 0, bit;
    if (dev->mt) slots = dev->mt->num_slots;
    else if (test_bit(ABS_MT_TRACKING_ID, dev->absbit) && dev->absinfo) {
        struct input_absinfo *id = &dev->absinfo[ABS_MT_TRACKING_ID];
        s64 range = (s64)id->maximum - id->minimum + 1;
        slots = range > 32 ? 32 : range < 2 ? 2 : range;
    } else if (test_bit(ABS_MT_POSITION_X, dev->absbit)) slots = 2;
    unsigned int count = 8 + slots + bitmap_weight(dev->relbit, REL_CNT);
    for_each_set_bit(bit, dev->absbit, ABS_CNT) count += input_is_mt_axis(bit) ? slots : 1;
    return count;
}

static void input_cleanse_bitmasks(struct input_dev *dev)
{
#define CLEANSE(type, member) \
    if (!test_bit(type, dev->evbit)) memset(dev->member, 0, sizeof(dev->member))
    CLEANSE(EV_KEY, keybit);
    CLEANSE(EV_REL, relbit);
    CLEANSE(EV_ABS, absbit);
    CLEANSE(EV_MSC, mscbit);
    CLEANSE(EV_LED, ledbit);
    CLEANSE(EV_SND, sndbit);
    CLEANSE(EV_FF, ffbit);
    CLEANSE(EV_SW, swbit);
#undef CLEANSE
}

static void __input_unregister_device(struct input_dev *dev)
{
    struct input_handle *handle, *next;
    unsigned long flags;
    mutex_lock(&dev->mutex);
    dev->going_away = true;
    spin_lock_irqsave(&dev->event_lock, flags);
    input_dev_release_keys(dev);
    list_for_each_entry(handle, &dev->h_list, d_node) handle->open = 0;
    dev->grab = NULL;
    spin_unlock_irqrestore(&dev->event_lock, flags);
    mutex_unlock(&dev->mutex);

    mutex_lock(&input_mutex);
    list_for_each_entry_safe(handle, next, &dev->h_list, d_node)
        handle->handler->disconnect(handle);
    timer_shutdown_sync(&dev->timer);
    list_del_init(&dev->node);
    mutex_unlock(&input_mutex);
    device_del(&dev->dev);
}

static void devm_input_device_unregister(void *data)
{
    __input_unregister_device(data);
}

/** @brief Publish capabilities, then connect all matching handlers under input_mutex. */
int input_register_device(struct input_dev *dev)
{
    struct input_handler *handler;
    if (device_is_registered(&dev->dev)) return -EBUSY;
    if (test_bit(EV_ABS, dev->evbit) && !dev->absinfo) return -EINVAL;
    set_bit(EV_SYN, dev->evbit);
    clear_bit(KEY_RESERVED, dev->keybit);
    input_cleanse_bitmasks(dev);
    unsigned int estimate = input_estimate_events_per_packet(dev);
    if (dev->hint_events_per_packet < estimate) dev->hint_events_per_packet = estimate;
    if (dev->hint_events_per_packet > UINT32_MAX - 2) return -ENOMEM;
    unsigned int capacity = dev->hint_events_per_packet + 2;
    if (dev->max_vals < capacity) {
        struct input_value *vals = kcalloc(capacity, sizeof(*vals), GFP_KERNEL);
        if (!vals) return -ENOMEM;
        unsigned long flags;
        spin_lock_irqsave(&dev->event_lock, flags);
        struct input_value *old = dev->vals;
        memcpy(vals, old, sizeof(*old) * dev->num_vals);
        dev->vals = vals;
        dev->max_vals = capacity;
        spin_unlock_irqrestore(&dev->event_lock, flags);
        kfree(old);
    }
    if (!dev->rep[REP_DELAY] && !dev->rep[REP_PERIOD]) input_enable_softrepeat(dev, 250, 33);
    if (!dev->getkeycode) dev->getkeycode = input_default_getkeycode;
    if (!dev->setkeycode) dev->setkeycode = input_default_setkeycode;
    int err = device_add(&dev->dev);
    if (err) return err;
    err = mutex_lock_interruptible(&input_mutex);
    if (err) {
        device_del(&dev->dev);
        return err;
    }
    list_add_tail(&dev->node, &input_dev_list);
    list_for_each_entry(handler, &input_handler_list, node) input_attach_handler(dev, handler);
    mutex_unlock(&input_mutex);
    if (dev->devres_managed) {
        err = devm_add_action(dev->dev.parent, devm_input_device_unregister, dev);
        if (err) __input_unregister_device(dev);
    }
    return err;
}
EXPORT_SYMBOL(input_register_device);

void input_unregister_device(struct input_dev *dev)
{
    if (dev->devres_managed)
        devm_remove_action(dev->dev.parent, devm_input_device_unregister, dev);
    __input_unregister_device(dev);
    if (!dev->devres_managed) input_put_device(dev);
}
EXPORT_SYMBOL(input_unregister_device);
