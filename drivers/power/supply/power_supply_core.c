/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/compiler.h>
#include <linux/power_supply.h>
#include <linux/device/class.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "power_supply.h"

static BLOCKING_NOTIFIER_HEAD(power_supply_notifier);

static const struct class power_supply_class = {
    .name = "power_supply",
    .dev_groups = power_supply_attr_groups,
    .dev_uevent = power_supply_uevent,
};

int power_supply_reg_notifier(struct notifier_block *nb)
{
    return blocking_notifier_chain_register(&power_supply_notifier, nb);
}
EXPORT_SYMBOL_GPL(power_supply_reg_notifier);

void power_supply_unreg_notifier(struct notifier_block *nb)
{
    blocking_notifier_chain_unregister(&power_supply_notifier, nb);
}
EXPORT_SYMBOL_GPL(power_supply_unreg_notifier);

bool psy_has_property(const struct power_supply_desc *desc, enum power_supply_property prop)
{
    for (size_t i = 0; i < desc->num_properties; ++i)
        if (desc->properties[i] == prop) return true;
    return false;
}

void *power_supply_get_drvdata(struct power_supply *psy)
{
    return psy->drv_data;
}
EXPORT_SYMBOL_GPL(power_supply_get_drvdata);

int power_supply_get_property(struct power_supply *psy, enum power_supply_property prop,
                              union power_supply_propval *val)
{
    if (atomic_read(&psy->use_cnt) <= 0 || READ_ONCE(psy->removing))
        return psy->initialized ? -ENODEV : -EAGAIN;
    if (!psy_has_property(psy->desc, prop)) return -EINVAL;
    return psy->desc->get_property(psy, prop, val);
}
EXPORT_SYMBOL_GPL(power_supply_get_property);

int power_supply_set_property(struct power_supply *psy, enum power_supply_property prop,
                              const union power_supply_propval *val)
{
    if (atomic_read(&psy->use_cnt) <= 0 || READ_ONCE(psy->removing) || !psy->desc->set_property)
        return -ENODEV;
    return psy->desc->set_property(psy, prop, val);
}
EXPORT_SYMBOL_GPL(power_supply_set_property);

int power_supply_property_is_writeable(struct power_supply *psy, enum power_supply_property prop)
{
    if (!psy->desc->property_is_writeable) return 0;
    return psy->desc->property_is_writeable(psy, prop);
}
EXPORT_SYMBOL_GPL(power_supply_property_is_writeable);

int power_supply_set_battery_charged(struct power_supply *psy)
{
    if (READ_ONCE(psy->removing) || psy->desc->type != POWER_SUPPLY_TYPE_BATTERY ||
        !psy->desc->set_charged) return -EINVAL;
    psy->desc->set_charged(psy);
    return 0;
}
EXPORT_SYMBOL_GPL(power_supply_set_battery_charged);

/** @brief Look up a supply by class name. Release with power_supply_put(). */
struct power_supply *power_supply_get_by_name(const char *name)
{
    struct device *dev = class_find_device_by_name(&power_supply_class, name);
    if (!dev) return NULL;
    struct power_supply *psy = dev_get_drvdata(dev);
    unsigned long flags;
    spin_lock_irqsave(&psy->changed_lock, flags);
    bool available = !psy->removing && psy->initialized;
    if (available) atomic_inc(&psy->use_cnt);
    spin_unlock_irqrestore(&psy->changed_lock, flags);
    if (!available) put_device(dev);
    return available ? psy : NULL;
}
EXPORT_SYMBOL_GPL(power_supply_get_by_name);

void power_supply_put(struct power_supply *psy)
{
    atomic_dec(&psy->use_cnt);
    put_device(&psy->dev);
}
EXPORT_SYMBOL_GPL(power_supply_put);

static bool supplies(struct power_supply *src, struct power_supply *sink)
{
    if (src == sink || READ_ONCE(src->removing) || READ_ONCE(sink->removing)) return false;
    if (sink->supplied_from) {
        for (size_t i = 0; i < sink->num_supplies; ++i)
            if (!strcmp(src->desc->name, sink->supplied_from[i])) return true;
    } else {
        for (size_t i = 0; i < src->num_supplicants; ++i)
            if (!strcmp(sink->desc->name, src->supplied_to[i])) return true;
    }
    return false;
}

struct supply_lookup {
    struct power_supply *sink;
    enum power_supply_property prop;
    union power_supply_propval *val;
    unsigned int found;
};

static int supplier_property(struct device *dev, void *arg)
{
    struct supply_lookup *q = arg;
    struct power_supply *src = dev_get_drvdata(dev);
    if (q->sink && !supplies(src, q->sink)) return 0;
    union power_supply_propval val;
    if (!q->sink && !power_supply_get_property(src, POWER_SUPPLY_PROP_SCOPE, &val) &&
        val.intval == POWER_SUPPLY_SCOPE_DEVICE) return 0;
    ++q->found;
    if (!q->sink && src->desc->type == POWER_SUPPLY_TYPE_BATTERY) return 0;
    if (power_supply_get_property(src, q->prop, &val)) return 0;
    if (!q->val) return val.intval;
    *q->val = val;
    return 1;
}

int power_supply_get_property_from_supplier(struct power_supply *psy, enum power_supply_property prop,
                                            union power_supply_propval *val)
{
    struct supply_lookup q = { .sink = psy, .prop = prop, .val = val };
    int rc = class_for_each_device(&power_supply_class, NULL, &q, supplier_property);
    return rc > 0 ? 0 : rc ? rc : -ENODEV;
}
EXPORT_SYMBOL_GPL(power_supply_get_property_from_supplier);

int power_supply_am_i_supplied(struct power_supply *psy)
{
    struct supply_lookup q = { .sink = psy, .prop = POWER_SUPPLY_PROP_ONLINE };
    int rc = class_for_each_device(&power_supply_class, NULL, &q, supplier_property);
    return q.found ? rc : -ENODEV;
}
EXPORT_SYMBOL_GPL(power_supply_am_i_supplied);

int power_supply_is_system_supplied(void)
{
    struct supply_lookup q = { .prop = POWER_SUPPLY_PROP_ONLINE };
    int rc = class_for_each_device(&power_supply_class, NULL, &q, supplier_property);
    return q.found ? rc : 1;
}
EXPORT_SYMBOL_GPL(power_supply_is_system_supplied);

void power_supply_external_power_changed(struct power_supply *psy)
{
    if (!READ_ONCE(psy->removing) && psy->desc->external_power_changed)
        psy->desc->external_power_changed(psy);
}
EXPORT_SYMBOL_GPL(power_supply_external_power_changed);

static int notify_consumer(struct device *dev, void *arg)
{
    struct power_supply *sink = dev_get_drvdata(dev);
    if (supplies(arg, sink)) power_supply_external_power_changed(sink);
    return 0;
}

static void power_supply_changed_work(struct work_struct *work)
{
    struct power_supply *psy = container_of(work, struct power_supply, changed_work);
    unsigned long flags;
    spin_lock_irqsave(&psy->changed_lock, flags);
    bool notify = psy->changed && !psy->removing;
    psy->changed = false;
    spin_unlock_irqrestore(&psy->changed_lock, flags);
    if (!notify) return;
    class_for_each_device(&power_supply_class, NULL, psy, notify_consumer);
    blocking_notifier_call_chain(&power_supply_notifier, PSY_EVENT_PROP_CHANGED, psy);
    kobject_uevent(&psy->dev.kobj, KOBJ_CHANGE);
}

/** @brief Coalesce power events and run consumer callbacks in process context. */
void power_supply_changed(struct power_supply *psy)
{
    unsigned long flags;
    spin_lock_irqsave(&psy->changed_lock, flags);
    if (!psy->removing) {
        psy->changed = true;
        schedule_work(&psy->changed_work);
    }
    spin_unlock_irqrestore(&psy->changed_lock, flags);
}
EXPORT_SYMBOL_GPL(power_supply_changed);

static void power_supply_deferred_register_work(struct work_struct *work)
{
    struct power_supply *psy = container_of(to_delayed_work(work), struct power_supply,
                                            deferred_register_work);
    power_supply_changed(psy);
}

static void power_supply_dev_release(struct device *dev)
{
    struct power_supply *psy = dev_get_drvdata(dev);
    fwnode_handle_put(dev->fwnode);
    kfree(psy);
}

int power_supply_for_each_device(void *data, int (*fn)(struct device *, void *))
{
    return class_for_each_device(&power_supply_class, NULL, data, fn);
}
EXPORT_SYMBOL_GPL(power_supply_for_each_device);

/** @brief Publish a supply. The caller keeps desc and driver data alive through unregister. */
struct power_supply *power_supply_register(struct device *parent, const struct power_supply_desc *desc,
                                           const struct power_supply_config *cfg)
{
    if (!desc || !desc->name || !desc->name[0] || !desc->properties ||
        !desc->num_properties || !desc->get_property) return ERR_PTR(-EINVAL);
    if (psy_has_property(desc, POWER_SUPPLY_PROP_USB_TYPE) && !desc->usb_types)
        return ERR_PTR(-EINVAL);
    for (size_t i = 0; i < desc->num_properties; ++i)
        if ((unsigned)desc->properties[i] > POWER_SUPPLY_PROP_SERIAL_NUMBER) return ERR_PTR(-EINVAL);
    struct power_supply *psy = kzalloc(sizeof(*psy), GFP_KERNEL);
    if (!psy) return ERR_PTR(-ENOMEM);
    device_initialize(&psy->dev);
    psy->desc = desc;
    psy->dev.parent = parent;
    psy->dev.class = &power_supply_class;
    psy->dev.release = power_supply_dev_release;
    dev_set_drvdata(&psy->dev, psy);
    if (cfg) {
        psy->dev.groups = cfg->attr_grp;
        psy->drv_data = cfg->drv_data;
        psy->of_node = cfg->of_node;
        psy->supplied_to = cfg->supplied_to;
        psy->num_supplicants = cfg->num_supplicants;
        device_set_node(&psy->dev, fwnode_handle_get(cfg->fwnode));
    }
    INIT_WORK(&psy->changed_work, power_supply_changed_work);
    INIT_DELAYED_WORK(&psy->deferred_register_work, power_supply_deferred_register_work);
    spin_lock_init(&psy->changed_lock);
    int rc = dev_set_name(&psy->dev, "%s", desc->name);
    if (!rc) rc = device_add(&psy->dev);
    if (rc) {
        put_device(&psy->dev);
        return ERR_PTR(rc);
    }
    unsigned long flags;
    spin_lock_irqsave(&psy->changed_lock, flags);
    atomic_inc(&psy->use_cnt);
    psy->initialized = true;
    spin_unlock_irqrestore(&psy->changed_lock, flags);
    queue_delayed_work(system_power_efficient_wq, &psy->deferred_register_work, msecs_to_jiffies(10));
    return psy;
}
EXPORT_SYMBOL_GPL(power_supply_register);

struct power_supply *power_supply_register_no_ws(struct device *parent, const struct power_supply_desc *desc,
                                                 const struct power_supply_config *cfg)
{
    return power_supply_register(parent, desc, cfg);
}
EXPORT_SYMBOL_GPL(power_supply_register_no_ws);

void power_supply_unregister(struct power_supply *psy)
{
    unsigned long flags;
    spin_lock_irqsave(&psy->changed_lock, flags);
    psy->removing = true;
    atomic_dec(&psy->use_cnt);
    spin_unlock_irqrestore(&psy->changed_lock, flags);
    cancel_delayed_work_sync(&psy->deferred_register_work);
    cancel_work_sync(&psy->changed_work);
    device_unregister(&psy->dev);
}
EXPORT_SYMBOL_GPL(power_supply_unregister);

static void devm_power_supply_unregister(void *data)
{
    power_supply_unregister(data);
}

struct power_supply *devm_power_supply_register(struct device *parent, const struct power_supply_desc *desc,
                                                const struct power_supply_config *cfg)
{
    if (!parent) return ERR_PTR(-EINVAL);
    struct power_supply *psy = power_supply_register(parent, desc, cfg);
    if (IS_ERR(psy)) return psy;
    int rc = devm_add_action_or_reset(parent, devm_power_supply_unregister, psy);
    return rc ? ERR_PTR(rc) : psy;
}
EXPORT_SYMBOL_GPL(devm_power_supply_register);

struct power_supply *devm_power_supply_register_no_ws(struct device *parent, const struct power_supply_desc *desc,
                                                      const struct power_supply_config *cfg)
{
    return devm_power_supply_register(parent, desc, cfg);
}
EXPORT_SYMBOL_GPL(devm_power_supply_register_no_ws);

static int __init power_supply_class_init(void)
{
    power_supply_init_attrs();
    return class_register(&power_supply_class);
}
subsys_initcall(power_supply_class_init);
