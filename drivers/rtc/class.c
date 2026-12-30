/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/init.h>
#include "rtc-core.h"

static DEFINE_IDA(rtc_ida);
static const struct class rtc_class = { .name = "rtc" };

static void rtc_device_release(struct device *dev)
{
    struct rtc_device *rtc = to_rtc_device(dev);
    ida_free(&rtc_ida, rtc->id);
    kfree(rtc);
}

static void devm_rtc_release_device(void *data)
{
    struct rtc_device *rtc = data;
    put_device(&rtc->dev);
}

struct rtc_device *devm_rtc_allocate_device(struct device *dev)
{
    struct rtc_device *rtc = kzalloc(sizeof(*rtc), GFP_KERNEL);
    if (!rtc) return ERR_PTR(-ENOMEM);
    int id = ida_alloc(&rtc_ida, GFP_KERNEL);
    if (id < 0) { kfree(rtc); return ERR_PTR(id); }

    rtc->id = id;
    rtc->irq_freq = 1;
    rtc->max_user_freq = 64;
    rtc->set_offset_nsec = NSEC_PER_SEC / 2;
    set_bit(RTC_FEATURE_ALARM, rtc->features);
    set_bit(RTC_FEATURE_UPDATE_INTERRUPT, rtc->features);
    mutex_init(&rtc->ops_lock);
    spin_lock_init(&rtc->irq_lock);
    init_waitqueue_head(&rtc->irq_queue);
    timerqueue_init_head(&rtc->timerqueue);
    rtc_timer_init(&rtc->aie_timer, rtc_aie_update_irq, rtc);
    rtc_timer_init(&rtc->uie_rtctimer, rtc_uie_update_irq, rtc);
    hrtimer_init(&rtc->pie_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    rtc->pie_timer.function = rtc_pie_update_irq;
    INIT_WORK(&rtc->irqwork, rtc_timer_do_work);
    device_initialize(&rtc->dev);
    rtc->dev.parent = dev;
    rtc->dev.class = &rtc_class;
    rtc->dev.release = rtc_device_release;
    rtc->dev.groups = rtc_get_dev_attribute_groups();
    int rc = dev_set_name(&rtc->dev, "rtc%d", id);
    if (rc) { put_device(&rtc->dev); return ERR_PTR(rc); }
    rc = devm_add_action_or_reset(dev, devm_rtc_release_device, rtc);
    return rc ? ERR_PTR(rc) : rtc;
}
EXPORT_SYMBOL_GPL(devm_rtc_allocate_device);

static void devm_rtc_unregister_device(void *data)
{
    struct rtc_device *rtc = data;
    mutex_lock(&rtc->ops_lock);
    rtc->ops = NULL;
    mutex_unlock(&rtc->ops_lock);
    hrtimer_cancel(&rtc->pie_timer);
    cancel_work_sync(&rtc->irqwork);
    wake_up_interruptible_all(&rtc->irq_queue);
    cdev_device_del(&rtc->char_dev, &rtc->dev);
}

int __devm_rtc_register_device(struct module *owner, struct rtc_device *rtc)
{
    if (!rtc->ops) return -EINVAL;
    rtc->owner = owner;
    if (!rtc->ops->set_alarm) clear_bit(RTC_FEATURE_ALARM, rtc->features);
    if (rtc->ops->set_offset) set_bit(RTC_FEATURE_CORRECTION, rtc->features);
    rtc_dev_prepare(rtc);
    int rc = cdev_device_add(&rtc->char_dev, &rtc->dev);
    if (rc) return rc;
    return devm_add_action_or_reset(rtc->dev.parent, devm_rtc_unregister_device, rtc);
}
EXPORT_SYMBOL_GPL(__devm_rtc_register_device);

struct rtc_device *devm_rtc_device_register(struct device *dev, const char *name,
                                            const struct rtc_class_ops *ops, struct module *owner)
{
    (void)name;
    struct rtc_device *rtc = devm_rtc_allocate_device(dev);
    if (IS_ERR(rtc)) return rtc;
    rtc->ops = ops;
    int rc = __devm_rtc_register_device(owner, rtc);
    return rc ? ERR_PTR(rc) : rtc;
}
EXPORT_SYMBOL_GPL(devm_rtc_device_register);

struct rtc_device *rtc_class_open(const char *name)
{
    struct device *dev = class_find_device_by_name(&rtc_class, name);
    if (!dev) return NULL;
    struct rtc_device *rtc = to_rtc_device(dev);
    if (try_module_get(rtc->owner)) return rtc;
    put_device(dev);
    return NULL;
}
EXPORT_SYMBOL_GPL(rtc_class_open);

void rtc_class_close(struct rtc_device *rtc)
{
    module_put(rtc->owner);
    put_device(&rtc->dev);
}
EXPORT_SYMBOL_GPL(rtc_class_close);

static int __init rtc_init(void)
{
    int rc = class_register(&rtc_class);
    if (rc) return rc;
    rc = rtc_dev_init();
    if (rc) class_unregister(&rtc_class);
    return rc;
}
subsys_initcall(rtc_init);
