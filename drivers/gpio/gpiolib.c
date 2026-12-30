/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/bitmap.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/property.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "gpiolib.h"

static const struct bus_type gpio_bus_type = { .name = "gpio" };
#define GPIO_DEV_MAX 256
static dev_t gpio_devt;
static DEFINE_IDA(gpio_ida);
static DEFINE_MUTEX(gpio_devices_lock);
static LIST_HEAD(gpio_devices);

static int __init gpiolib_dev_init(void)
{
    int ret = bus_register(&gpio_bus_type);
#ifdef CONFIG_GPIO_CDEV
    if (!ret) {
        ret = alloc_chrdev_region(&gpio_devt, 0, GPIO_DEV_MAX, "gpiochip");
        if (ret) bus_unregister(&gpio_bus_type);
    }
#endif
    return ret;
}
core_initcall(gpiolib_dev_init);

void *gpiochip_get_data(struct gpio_chip *gc)
{
    return gc->gpiodev->data;
}
EXPORT_SYMBOL_GPL(gpiochip_get_data);

bool gpiochip_line_is_valid(const struct gpio_chip *gc, unsigned int offset)
{
    return offset < gc->ngpio && (!gc->valid_mask || test_bit(offset, gc->valid_mask));
}
EXPORT_SYMBOL_GPL(gpiochip_line_is_valid);

static bool gpiochip_irqchip_irq_valid(const struct gpio_chip *gc, unsigned int offset)
{
    return gpiochip_line_is_valid(gc, offset) &&
           (!gc->irq.valid_mask || test_bit(offset, gc->irq.valid_mask));
}

struct gpio_device *gpio_device_get(struct gpio_device *gdev)
{
    return gdev && get_device(&gdev->dev) ? gdev : NULL;
}
EXPORT_SYMBOL_GPL(gpio_device_get);

void gpio_device_put(struct gpio_device *gdev)
{
    if (gdev) put_device(&gdev->dev);
}
EXPORT_SYMBOL_GPL(gpio_device_put);

struct device *gpio_device_to_device(struct gpio_device *gdev)
{
    return &gdev->dev;
}
EXPORT_SYMBOL_GPL(gpio_device_to_device);

struct gpio_chip *gpio_device_get_chip(struct gpio_device *gdev)
{
    return rcu_access_pointer(gdev->chip);
}
EXPORT_SYMBOL_GPL(gpio_device_get_chip);

struct gpio_device *gpiod_to_gpio_device(struct gpio_desc *desc)
{
    return desc->gdev;
}
EXPORT_SYMBOL_GPL(gpiod_to_gpio_device);

struct gpio_chip *gpiod_to_chip(const struct gpio_desc *desc)
{
    return desc ? gpio_device_get_chip(desc->gdev) : NULL;
}
EXPORT_SYMBOL_GPL(gpiod_to_chip);

struct gpio_desc *gpio_device_get_desc(struct gpio_device *gdev, unsigned int offset)
{
    return offset < gdev->ngpio ? &gdev->descs[offset] : ERR_PTR(-EINVAL);
}
EXPORT_SYMBOL_GPL(gpio_device_get_desc);

struct gpio_desc *gpiochip_get_desc(struct gpio_chip *gc, unsigned int offset)
{
    if (!gc || !gc->gpiodev) return ERR_PTR(-ENODEV);
    return gpio_device_get_desc(gc->gpiodev, offset);
}

static int match_fwnode(struct device *dev, const void *data)
{
    return dev_fwnode(dev) == data;
}

static int match_label(struct device *dev, const void *data)
{
    struct gpio_device *gdev = container_of(dev, struct gpio_device, dev);
    return !strcmp(gdev->label, data);
}

struct gpio_device *gpio_device_find_by_fwnode(const struct fwnode_handle *fwnode)
{
    if (!fwnode) return NULL;
    struct device *dev = bus_find_device(&gpio_bus_type, NULL, fwnode, match_fwnode);
    return dev ? container_of(dev, struct gpio_device, dev) : NULL;
}
EXPORT_SYMBOL_GPL(gpio_device_find_by_fwnode);

struct gpio_device *gpio_device_find_by_label(const char *label)
{
    if (!label) return NULL;
    struct device *dev = bus_find_device(&gpio_bus_type, NULL, label, match_label);
    return dev ? container_of(dev, struct gpio_device, dev) : NULL;
}
EXPORT_SYMBOL_GPL(gpio_device_find_by_label);

int gpiochip_lock_as_irq(struct gpio_chip *gc, unsigned int offset)
{
    if (!gpiochip_irqchip_irq_valid(gc, offset)) return -ENXIO;
    struct gpio_desc *desc = gpiochip_get_desc(gc, offset);
    if (test_bit(FLAG_IS_OUT, &desc->flags) && !test_bit(FLAG_OPEN_DRAIN, &desc->flags))
        return -EIO;
    set_bit(FLAG_USED_AS_IRQ, &desc->flags);
    set_bit(FLAG_IRQ_IS_ENABLED, &desc->flags);
    return 0;
}
EXPORT_SYMBOL_GPL(gpiochip_lock_as_irq);

void gpiochip_unlock_as_irq(struct gpio_chip *gc, unsigned int offset)
{
    struct gpio_desc *desc = gpiochip_get_desc(gc, offset);
    if (IS_ERR(desc)) return;
    clear_bit(FLAG_IRQ_IS_ENABLED, &desc->flags);
    clear_bit(FLAG_USED_AS_IRQ, &desc->flags);
}
EXPORT_SYMBOL_GPL(gpiochip_unlock_as_irq);

void gpiochip_enable_irq(struct gpio_chip *gc, unsigned int offset)
{
    struct gpio_desc *desc = gpiochip_get_desc(gc, offset);
    if (!IS_ERR(desc)) set_bit(FLAG_IRQ_IS_ENABLED, &desc->flags);
}
EXPORT_SYMBOL_GPL(gpiochip_enable_irq);

void gpiochip_disable_irq(struct gpio_chip *gc, unsigned int offset)
{
    struct gpio_desc *desc = gpiochip_get_desc(gc, offset);
    if (!IS_ERR(desc)) clear_bit(FLAG_IRQ_IS_ENABLED, &desc->flags);
}
EXPORT_SYMBOL_GPL(gpiochip_disable_irq);

int gpiochip_irq_reqres(struct irq_data *data)
{
    return gpiochip_lock_as_irq(irq_data_get_irq_chip_data(data), irqd_to_hwirq(data));
}
EXPORT_SYMBOL_GPL(gpiochip_irq_reqres);

void gpiochip_irq_relres(struct irq_data *data)
{
    gpiochip_unlock_as_irq(irq_data_get_irq_chip_data(data), irqd_to_hwirq(data));
}
EXPORT_SYMBOL_GPL(gpiochip_irq_relres);

static int gpiochip_irq_map(struct irq_domain *domain, unsigned int irq, irq_hw_number_t hwirq)
{
    struct gpio_chip *gc = domain->host_data;
    if (!gpiochip_irqchip_irq_valid(gc, hwirq)) return -ENXIO;
    irq_domain_set_info(domain, irq, hwirq, gc->irq.chip, gc, gc->irq.handler, NULL, NULL);
    if (gc->irq.default_type)
        return irq_set_irq_type(irq, gc->irq.default_type);
    return 0;
}

static const struct irq_domain_ops gpiochip_domain_ops = { .map = gpiochip_irq_map };

static int gpiochip_to_irq(struct gpio_chip *gc, unsigned int offset)
{
    if (!gc->irq.initialized) return -EPROBE_DEFER;
    if (!gpiochip_irqchip_irq_valid(gc, offset)) return -ENXIO;
    unsigned int irq = irq_create_mapping(gc->irq.domain, offset);
    return irq ? (int)irq : -ENXIO;
}

/** @brief Resolve a hardware line to its Linux interrupt without enabling it. */
int gpiod_to_irq(const struct gpio_desc *desc)
{
    if (IS_ERR_OR_NULL(desc)) return -EINVAL;
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    int irq = !gc ? -ENODEV : !gc->to_irq ? -ENXIO : gc->to_irq(gc, gpio_chip_hwgpio(desc));
    srcu_read_unlock(&gdev->srcu, idx);
    return irq ? irq : -ENXIO;
}
EXPORT_SYMBOL_GPL(gpiod_to_irq);

static int gpiochip_add_irqchip(struct gpio_chip *gc)
{
    struct gpio_irq_chip *girq = &gc->irq;
    if (!girq->chip) return 0;
    if (girq->init_valid_mask) {
        girq->valid_mask = kcalloc(BITS_TO_LONGS(gc->ngpio), sizeof(unsigned long), GFP_KERNEL);
        if (!girq->valid_mask) return -ENOMEM;
        bitmap_fill(girq->valid_mask, gc->ngpio);
        girq->init_valid_mask(gc, girq->valid_mask, gc->ngpio);
    }
    if (girq->init_hw) {
        int ret = girq->init_hw(gc);
        if (ret) return ret;
    }
    girq->domain = irq_domain_create_linear(gc->fwnode, gc->ngpio,
            girq->domain_ops ? girq->domain_ops : &gpiochip_domain_ops, gc);
    if (!girq->domain) return -ENOMEM;
    irq_domain_set_pm_device(girq->domain, gc->parent);
    if (!gc->to_irq) gc->to_irq = gpiochip_to_irq;
    girq->initialized = true;
    return 0;
}

static void gpiochip_remove_irqchip(struct gpio_chip *gc)
{
    struct gpio_irq_chip *girq = &gc->irq;
    if (girq->initialized) {
        girq->initialized = false;
        for (unsigned int i = 0; i < gc->ngpio; i++) {
            unsigned int irq = irq_find_mapping(girq->domain, i);
            if (irq) irq_dispose_mapping(irq);
        }
        irq_domain_remove(girq->domain);
        girq->domain = NULL;
    }
    if (girq->init_valid_mask) {
        kfree(girq->valid_mask);
        girq->valid_mask = NULL;
    }
}

static void gpio_device_release(struct device *dev)
{
    struct gpio_device *gdev = container_of(dev, struct gpio_device, dev);
    cleanup_srcu_struct(&gdev->srcu);
    ida_free(&gpio_ida, gdev->id);
    kfree(gdev->label);
    kfree(gdev->descs);
    kfree(gdev);
}

static int gpiochip_reserve_range(struct gpio_device *gdev, int base)
{
    struct gpio_device *pos;
    int start = base < 0 ? 512 : base;
    mutex_lock(&gpio_devices_lock);
    list_for_each_entry(pos, &gpio_devices, list) {
        if (start <= pos->base - (int)gdev->ngpio) break;
        if (pos->base + pos->ngpio <= start) continue;
        if (base >= 0) {
            mutex_unlock(&gpio_devices_lock);
            return -EBUSY;
        }
        start = pos->base + pos->ngpio;
    }
    if (start > __INT_MAX__ - gdev->ngpio) {
        mutex_unlock(&gpio_devices_lock);
        return -ENOSPC;
    }
    gdev->base = start;
    list_add_tail(&gdev->list, &pos->list);
    mutex_unlock(&gpio_devices_lock);
    return 0;
}

static void gpiochip_release_range(struct gpio_device *gdev)
{
    mutex_lock(&gpio_devices_lock);
    list_del(&gdev->list);
    mutex_unlock(&gpio_devices_lock);
}

/** @brief Publish a chip after its descriptors, line masks and IRQ domain are ready. */
static int gpiochip_set_names(struct gpio_chip *gc)
{
    struct gpio_device *gdev = gc->gpiodev;
    const char **names;
    int count = device_property_string_array_count(&gdev->dev, "gpio-line-names");
    if (count <= gc->offset) return 0;
    names = kcalloc(count, sizeof(*names), GFP_KERNEL);
    if (!names) return -ENOMEM;
    int ret = device_property_read_string_array(&gdev->dev, "gpio-line-names", names, count);
    for (int i = 0; i < gc->ngpio && i + gc->offset < ret; ++i) {
        const char *name = names[gc->offset + i];
        if (name && *name) gdev->descs[i].name = name;
    }
    kfree(names);
    return ret < 0 ? ret : 0;
}

int gpiochip_add_data_with_key(struct gpio_chip *gc, void *data,
                               struct lock_class_key *lock_key, struct lock_class_key *request_key)
{
    (void)lock_key; (void)request_key;
    if (!gc || !gc->ngpio || gc->gpiodev) return -EINVAL;
    struct gpio_device *gdev = kzalloc(sizeof(*gdev), GFP_KERNEL);
    if (!gdev) return -ENOMEM;
    int ret = ida_alloc_max(&gpio_ida, GPIO_DEV_MAX - 1, GFP_KERNEL);
    if (ret < 0) {
        kfree(gdev);
        return ret;
    }
    gdev->id = ret;
    init_srcu_struct(&gdev->srcu);
#ifdef CONFIG_GPIO_CDEV
    BLOCKING_INIT_NOTIFIER_HEAD(&gdev->line_state_notifier);
    BLOCKING_INIT_NOTIFIER_HEAD(&gdev->device_notifier);
#endif
    device_initialize(&gdev->dev);
    gdev->dev.bus = &gpio_bus_type;
    gdev->dev.parent = gc->parent;
    gdev->dev.release = gpio_device_release;
    if (!gc->fwnode && gc->parent) gc->fwnode = dev_fwnode(gc->parent);
    device_set_node(&gdev->dev, gc->fwnode);
    ret = dev_set_name(&gdev->dev, "gpiochip%d", gdev->id);
    if (ret) goto put;
    const char *label = gc->label ? gc->label : dev_name(&gdev->dev);
    gdev->label = kstrdup(label, GFP_KERNEL);
    gdev->descs = kcalloc(gc->ngpio, sizeof(*gdev->descs), GFP_KERNEL);
    ret = -ENOMEM;
    if (!gdev->label || !gdev->descs) goto put;
    INIT_LIST_HEAD(&gdev->pin_ranges);
    gdev->data = data;
    gdev->can_sleep = gc->can_sleep;
    gdev->ngpio = gc->ngpio;
    for (unsigned int i = 0; i < gc->ngpio; ++i) {
        gdev->descs[i].gdev = gdev;
        if (gc->names) gdev->descs[i].name = gc->names[i];
        mutex_init(&gdev->descs[i].mutex);
    }
    ret = gpiochip_reserve_range(gdev, gc->base);
    if (ret) goto put;
    gc->base = gdev->base;
    gc->gpiodev = gdev;
    rcu_assign_pointer(gdev->chip, gc);
    ret = gpiochip_set_names(gc);
    if (ret) goto remove;
    if (gc->init_valid_mask) {
        gc->valid_mask = kcalloc(BITS_TO_LONGS(gc->ngpio), sizeof(unsigned long), GFP_KERNEL);
        ret = -ENOMEM;
        if (!gc->valid_mask) goto remove;
        bitmap_fill(gc->valid_mask, gc->ngpio);
        ret = gc->init_valid_mask(gc, gc->valid_mask, gc->ngpio);
        if (ret) goto remove;
    }
    for (unsigned int i = 0; i < gc->ngpio; ++i) {
        bool out = gc->get_direction && gpiochip_line_is_valid(gc, i) ?
                   gc->get_direction(gc, i) == GPIO_LINE_DIRECTION_OUT : !gc->direction_input;
        if (out) set_bit(FLAG_IS_OUT, &gdev->descs[i].flags);
    }
    if (gc->add_pin_ranges) {
        ret = gc->add_pin_ranges(gc);
        if (ret) goto remove;
    }
    ret = gpiochip_add_irqchip(gc);
    if (!ret) ret = gpiolib_cdev_register(gdev, gpio_devt);
    if (!ret) {
        acpi_gpiochip_add(gc);
        return 0;
    }
remove:
    gpiochip_remove_irqchip(gc);
    gpiochip_remove_pin_ranges(gc);
    if (gc->init_valid_mask) {
        kfree(gc->valid_mask);
        gc->valid_mask = NULL;
    }
    gc->gpiodev = NULL;
    gpiochip_release_range(gdev);
put:
    gpio_device_put(gdev);
    return ret;
}
EXPORT_SYMBOL_GPL(gpiochip_add_data_with_key);

/** @brief Detach providers after draining in-flight operations. Descriptors hold device refs. */
void gpiochip_remove(struct gpio_chip *gc)
{
    struct gpio_device *gdev = gc->gpiodev;
    if (!gdev) return;
    acpi_gpiochip_remove(gc);
    rcu_assign_pointer(gdev->chip, NULL);
    synchronize_srcu(&gdev->srcu);
    gpiolib_cdev_unregister(gdev);
    gpiochip_remove_irqchip(gc);
    gpiochip_remove_pin_ranges(gc);
    if (gc->init_valid_mask) {
        kfree(gc->valid_mask);
        gc->valid_mask = NULL;
    }
    gc->gpiodev = NULL;
    gpiochip_release_range(gdev);
    gpio_device_put(gdev);
}
EXPORT_SYMBOL_GPL(gpiochip_remove);

static void devm_gpio_chip_release(void *data)
{
    gpiochip_remove(data);
}

int devm_gpiochip_add_data_with_key(struct device *dev, struct gpio_chip *gc, void *data,
                                    struct lock_class_key *lock_key, struct lock_class_key *request_key)
{
    int ret = gpiochip_add_data_with_key(gc, data, lock_key, request_key);
    return ret ? ret : devm_add_action_or_reset(dev, devm_gpio_chip_release, gc);
}
EXPORT_SYMBOL_GPL(devm_gpiochip_add_data_with_key);

int gpio_device_get_base(struct gpio_device *gdev)
{
    return gdev->base;
}
EXPORT_SYMBOL_GPL(gpio_device_get_base);

const char *gpio_device_get_label(struct gpio_device *gdev)
{
    return gdev->label;
}
EXPORT_SYMBOL_GPL(gpio_device_get_label);

int gpiod_cansleep(const struct gpio_desc *desc)
{
    return desc && desc->gdev->can_sleep;
}
EXPORT_SYMBOL_GPL(gpiod_cansleep);

int gpiod_is_active_low(const struct gpio_desc *desc)
{
    return desc && test_bit(FLAG_ACTIVE_LOW, &desc->flags);
}
EXPORT_SYMBOL_GPL(gpiod_is_active_low);

int gpiod_get_direction(struct gpio_desc *desc)
{
    if (!desc) return 0;
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    int ret = !gc ? -ENODEV : !gc->get_direction ? -ENOTSUPP :
              gc->get_direction(gc, gpio_chip_hwgpio(desc));
    if (ret == GPIO_LINE_DIRECTION_IN) clear_bit(FLAG_IS_OUT, &desc->flags);
    if (ret == GPIO_LINE_DIRECTION_OUT) set_bit(FLAG_IS_OUT, &desc->flags);
    srcu_read_unlock(&gdev->srcu, idx);
    return ret;
}
EXPORT_SYMBOL_GPL(gpiod_get_direction);

static int gpio_set_bias(struct gpio_desc *desc)
{
    enum pin_config_param bias;
    if (test_bit(FLAG_BIAS_DISABLE, &desc->flags)) bias = PIN_CONFIG_BIAS_DISABLE;
    else if (test_bit(FLAG_PULL_UP, &desc->flags)) bias = PIN_CONFIG_BIAS_PULL_UP;
    else if (test_bit(FLAG_PULL_DOWN, &desc->flags)) bias = PIN_CONFIG_BIAS_PULL_DOWN;
    else return 0;
    int ret = gpiod_set_config(desc, pinconf_to_config_packed(bias, bias != PIN_CONFIG_BIAS_DISABLE));
    return ret == -ENOTSUPP ? 0 : ret;
}

int gpiod_direction_input(struct gpio_desc *desc)
{
    if (!desc) return 0;
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    int offset = gpio_chip_hwgpio(desc);
    int ret = 0;
    if (!gc) ret = -ENODEV;
    else if (!gc->get) ret = -EIO;
    else if (gc->direction_input) ret = gc->direction_input(gc, offset);
    else if (gc->get_direction && gc->get_direction(gc, offset) != GPIO_LINE_DIRECTION_IN)
        ret = -EIO;
    if (!ret) {
        clear_bit(FLAG_IS_OUT, &desc->flags);
        ret = gpio_set_bias(desc);
    }
    srcu_read_unlock(&gdev->srcu, idx);
    return ret;
}
EXPORT_SYMBOL_GPL(gpiod_direction_input);

int gpiod_direction_output_raw(struct gpio_desc *desc, int value)
{
    if (!desc) return 0;
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    int offset = gpio_chip_hwgpio(desc);
    int ret = 0;
    if (!gc) ret = -ENODEV;
    else if (gc->direction_output) ret = gc->direction_output(gc, offset, !!value);
    else if (!gc->set || (gc->get_direction && gc->get_direction(gc, offset) != GPIO_LINE_DIRECTION_OUT))
        ret = -EIO;
    else gc->set(gc, offset, !!value);
    if (!ret) set_bit(FLAG_IS_OUT, &desc->flags);
    srcu_read_unlock(&gdev->srcu, idx);
    return ret;
}
EXPORT_SYMBOL_GPL(gpiod_direction_output_raw);

int gpiod_direction_output(struct gpio_desc *desc, int value)
{
    if (!desc) return 0;
    if (test_bit(FLAG_USED_AS_IRQ, &desc->flags) && test_bit(FLAG_IRQ_IS_ENABLED, &desc->flags))
        return -EIO;
    value = !!value ^ gpiod_is_active_low(desc);
    bool drain = test_bit(FLAG_OPEN_DRAIN, &desc->flags);
    bool source = test_bit(FLAG_OPEN_SOURCE, &desc->flags);
    enum pin_config_param mode = drain ? PIN_CONFIG_DRIVE_OPEN_DRAIN :
                                 source ? PIN_CONFIG_DRIVE_OPEN_SOURCE : PIN_CONFIG_DRIVE_PUSH_PULL;
    int ret = gpiod_set_config(desc, pinconf_to_config_packed(mode, 0));
    if (ret && ((drain && value) || (source && !value))) {
        ret = gpiod_direction_input(desc);
        if (!ret) set_bit(FLAG_IS_OUT, &desc->flags);
        return ret;
    }
    ret = gpio_set_bias(desc);
    return ret ? ret : gpiod_direction_output_raw(desc, value);
}
EXPORT_SYMBOL_GPL(gpiod_direction_output);

int gpiod_get_raw_value(const struct gpio_desc *desc)
{
    if (!desc) return 0;
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    int ret = !gc ? -ENODEV : !gc->get ? -EIO : gc->get(gc, gpio_chip_hwgpio(desc));
    srcu_read_unlock(&gdev->srcu, idx);
    return ret < 0 ? ret : !!ret;
}
EXPORT_SYMBOL_GPL(gpiod_get_raw_value);

int gpiod_get_value(const struct gpio_desc *desc)
{
    int value = gpiod_get_raw_value(desc);
    return value < 0 ? value : value ^ gpiod_is_active_low(desc);
}
EXPORT_SYMBOL_GPL(gpiod_get_value);

void gpiod_set_raw_value(struct gpio_desc *desc, int value)
{
    if (!desc) return;
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    if (gc && gc->set) gc->set(gc, gpio_chip_hwgpio(desc), !!value);
    srcu_read_unlock(&gdev->srcu, idx);
}
EXPORT_SYMBOL_GPL(gpiod_set_raw_value);

void gpiod_set_value(struct gpio_desc *desc, int value)
{
    if (!desc) return;
    if (test_bit(FLAG_OPEN_DRAIN, &desc->flags) || test_bit(FLAG_OPEN_SOURCE, &desc->flags))
        gpiod_direction_output(desc, value);
    else
        gpiod_set_raw_value(desc, !!value ^ gpiod_is_active_low(desc));
}
EXPORT_SYMBOL_GPL(gpiod_set_value);

int gpiod_get_raw_value_cansleep(const struct gpio_desc *desc) { return gpiod_get_raw_value(desc); }
int gpiod_get_value_cansleep(const struct gpio_desc *desc) { return gpiod_get_value(desc); }
void gpiod_set_raw_value_cansleep(struct gpio_desc *desc, int value) { gpiod_set_raw_value(desc, value); }
void gpiod_set_value_cansleep(struct gpio_desc *desc, int value) { gpiod_set_value(desc, value); }
EXPORT_SYMBOL_GPL(gpiod_get_raw_value_cansleep);
EXPORT_SYMBOL_GPL(gpiod_get_value_cansleep);
EXPORT_SYMBOL_GPL(gpiod_set_raw_value_cansleep);
EXPORT_SYMBOL_GPL(gpiod_set_value_cansleep);

static DEFINE_MUTEX(gpio_lookup_lock);
static LIST_HEAD(gpio_lookup_list);

void gpiod_add_lookup_table(struct gpiod_lookup_table *table)
{
    mutex_lock(&gpio_lookup_lock);
    list_add_tail(&table->list, &gpio_lookup_list);
    mutex_unlock(&gpio_lookup_lock);
}
EXPORT_SYMBOL_GPL(gpiod_add_lookup_table);

void gpiod_add_lookup_tables(struct gpiod_lookup_table **tables, size_t n)
{
    for (size_t i = 0; i < n; ++i) gpiod_add_lookup_table(tables[i]);
}
EXPORT_SYMBOL_GPL(gpiod_add_lookup_tables);

void gpiod_remove_lookup_table(struct gpiod_lookup_table *table)
{
    mutex_lock(&gpio_lookup_lock);
    list_del_init(&table->list);
    mutex_unlock(&gpio_lookup_lock);
}
EXPORT_SYMBOL_GPL(gpiod_remove_lookup_table);

static bool gpio_id_match(const char *a, const char *b)
{
    return a == b || (a && b && !strcmp(a, b));
}

static struct gpiod_lookup *gpiod_find_lookup_table(struct device *dev)
{
    struct gpiod_lookup_table *table;
    const char *id = dev ? dev_name(dev) : NULL;
    list_for_each_entry(table, &gpio_lookup_list, list)
        if (gpio_id_match(id, table->dev_id)) return table->table;
    return NULL;
}

/* Keep a device reference when resolving line names, including across hot unplug. */
static struct gpio_desc *gpio_name_to_desc(const char *name)
{
    struct gpio_device *gdev;
    struct gpio_desc *desc = ERR_PTR(-EPROBE_DEFER);
    mutex_lock(&gpio_devices_lock);
    list_for_each_entry(gdev, &gpio_devices, list) {
        if (!device_is_registered(&gdev->dev)) continue;
        int idx = srcu_read_lock(&gdev->srcu);
        struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
        if (gc) {
            for (unsigned int i = 0; i < gdev->ngpio; i++) {
                if (!gpio_id_match(gdev->descs[i].name, name)) continue;
                gpio_device_get(gdev);
                desc = &gdev->descs[i];
                break;
            }
        }
        srcu_read_unlock(&gdev->srcu, idx);
        if (!IS_ERR(desc)) break;
    }
    mutex_unlock(&gpio_devices_lock);
    return desc;
}

static struct gpio_desc *gpiod_find(struct device *dev, const char *id,
                                    unsigned int index, unsigned long *lookup)
{
    struct gpio_desc *desc = ERR_PTR(-ENOENT);
    mutex_lock(&gpio_lookup_lock);
    for (struct gpiod_lookup *p = gpiod_find_lookup_table(dev); p && p->key; ++p) {
        if (index != p->idx || (p->con_id && !gpio_id_match(p->con_id, id))) continue;
        *lookup = p->flags;
        if (p->chip_hwnum == UINT16_MAX) {
            desc = gpio_name_to_desc(p->key);
        } else {
            struct gpio_device *gdev = gpio_device_find_by_label(p->key);
            if (gdev) {
                desc = gpio_device_get_desc(gdev, p->chip_hwnum);
                if (IS_ERR(desc)) gpio_device_put(gdev);
            } else {
                desc = ERR_PTR(-EPROBE_DEFER);
            }
        }
        break;
    }
    mutex_unlock(&gpio_lookup_lock);
    return desc;
}

int gpiod_count(struct device *dev, const char *id)
{
    struct fwnode_handle *node = dev ? dev_fwnode(dev) : NULL;
    int count = -ENOENT;
    for (; !IS_ERR_OR_NULL(node); node = node->secondary) {
        if (is_software_node(node)) count = gpio_count_references(node, id, 2);
#ifdef CONFIG_ACPI
        else if (is_acpi_device_node(node)) count = acpi_gpio_count(node, id);
#endif
        if (count != -ENOENT) return count;
    }
    count = 0;
    mutex_lock(&gpio_lookup_lock);
    for (struct gpiod_lookup *p = gpiod_find_lookup_table(dev); p && p->key; ++p)
        if (gpio_id_match(id, p->con_id)) count++;
    mutex_unlock(&gpio_lookup_lock);
    return count ? count : -ENOENT;
}
EXPORT_SYMBOL_GPL(gpiod_count);

static int gpio_link_supplier(struct device *dev, struct gpio_device *gdev)
{
    if (!dev || (dev->links.status != DL_DEV_PROBING && dev->links.status != DL_DEV_DRIVER_BOUND))
        return 0;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    struct device *supplier = gc ? get_device(gc->parent) : NULL;
    srcu_read_unlock(&gdev->srcu, idx);
    int ret = gc ? 0 : -EPROBE_DEFER;
    if (supplier && supplier != dev && supplier->bus) {
        struct device_link *link = device_link_add(dev, supplier, DL_FLAG_AUTOPROBE_CONSUMER);
        if (!link || (link->status != DL_STATE_ACTIVE && link->status != DL_STATE_CONSUMER_PROBE))
            ret = -EPROBE_DEFER;
    }
    put_device(supplier);
    return ret;
}

void gpiod_clear_flags(struct gpio_desc *desc)
{
    clear_bit(FLAG_ACTIVE_LOW, &desc->flags);
    clear_bit(FLAG_OPEN_DRAIN, &desc->flags);
    clear_bit(FLAG_OPEN_SOURCE, &desc->flags);
    clear_bit(FLAG_PULL_UP, &desc->flags);
    clear_bit(FLAG_PULL_DOWN, &desc->flags);
    clear_bit(FLAG_BIAS_DISABLE, &desc->flags);
    clear_bit(FLAG_TRANSITORY, &desc->flags);
    clear_bit(FLAG_EDGE_RISING, &desc->flags);
    clear_bit(FLAG_EDGE_FALLING, &desc->flags);
    clear_bit(FLAG_EVENT_CLOCK_REALTIME, &desc->flags);
    desc->debounce_period_us = 0;
}

int gpiod_set_transitory(struct gpio_desc *desc, bool transitory)
{
    if (!desc) return 0;
    if (transitory) set_bit(FLAG_TRANSITORY, &desc->flags);
    else clear_bit(FLAG_TRANSITORY, &desc->flags);
    int ret = gpiod_set_config(desc, pinconf_to_config_packed(PIN_CONFIG_PERSIST_STATE, !transitory));
    return ret == -ENOTSUPP ? 0 : ret;
}

int gpiod_configure_flags(struct gpio_desc *desc, const char *id, unsigned long lookup,
                          enum gpiod_flags flags)
{
    (void)id;
    unsigned long bias = lookup & (GPIO_PULL_UP | GPIO_PULL_DOWN | GPIO_PULL_DISABLE);
    if (bias & (bias - 1)) return -EINVAL;
    if (flags & GPIOD_FLAGS_BIT_OPEN_DRAIN) lookup |= GPIO_OPEN_DRAIN;
    if ((lookup & GPIO_OPEN_DRAIN) && (lookup & GPIO_OPEN_SOURCE)) return -EINVAL;
    if (lookup & GPIO_ACTIVE_LOW) set_bit(FLAG_ACTIVE_LOW, &desc->flags);
    if (lookup & GPIO_OPEN_DRAIN) set_bit(FLAG_OPEN_DRAIN, &desc->flags);
    if (lookup & GPIO_OPEN_SOURCE) set_bit(FLAG_OPEN_SOURCE, &desc->flags);
    if (bias & GPIO_PULL_UP) set_bit(FLAG_PULL_UP, &desc->flags);
    if (bias & GPIO_PULL_DOWN) set_bit(FLAG_PULL_DOWN, &desc->flags);
    if (bias & GPIO_PULL_DISABLE) set_bit(FLAG_BIAS_DISABLE, &desc->flags);

    int ret = gpiod_set_transitory(desc, lookup & GPIO_TRANSITORY);
    if (ret || !(flags & GPIOD_FLAGS_BIT_DIR_SET)) return ret;
    if (flags & GPIOD_FLAGS_BIT_DIR_OUT)
        return gpiod_direction_output(desc, flags & GPIOD_FLAGS_BIT_DIR_VAL);
    return gpiod_direction_input(desc);
}

/* Each successful lookup supplies a gpio_device reference for the caller. */
int gpiod_request_config(struct gpio_desc *desc, const char *label, unsigned long lookup,
                         enum gpiod_flags flags)
{
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    unsigned int offset = gpio_chip_hwgpio(desc);
    int ret = -ENODEV;
    if (!gc || !gpiochip_line_is_valid(gc, offset)) goto out;
    mutex_lock(&desc->mutex);
    if (desc->users) {
        ret = -EBUSY;
        if ((flags & GPIOD_FLAGS_BIT_NONEXCLUSIVE) && desc->users < UINT32_MAX) {
            ++desc->users;
            ret = 0;
        }
        goto unlock;
    }
    char *name = kstrdup(label ? label : "?", GFP_KERNEL);
    ret = -ENOMEM;
    if (!name) goto unlock;
    ret = gc->request ? gc->request(gc, offset) : 0;
    if (!ret) {
        if (gc->get_direction) gpiod_get_direction(desc);
        ret = gpiod_configure_flags(desc, label, lookup, flags);
        if (ret) {
            if (gc->free) gc->free(gc, offset);
            gpiod_clear_flags(desc);
        }
    }
    if (ret) kfree(name);
    else {
        desc->label = name;
        desc->users = 1;
        set_bit(FLAG_REQUESTED, &desc->flags);
    }
unlock:
    mutex_unlock(&desc->mutex);
out:
    srcu_read_unlock(&gdev->srcu, idx);
    return ret;
}

struct gpio_desc *gpiochip_request_own_desc(struct gpio_chip *gc, unsigned int hwnum,
                                            const char *label, enum gpio_lookup_flags lflags,
                                            enum gpiod_flags dflags)
{
    struct gpio_desc *desc = gpiochip_get_desc(gc, hwnum);
    if (IS_ERR(desc)) return desc;
    gpio_device_get(desc->gdev);
    int ret = gpiod_request_config(desc, label, lflags, dflags);
    if (ret) gpio_device_put(desc->gdev);
    else gpiod_line_state_notify(desc, GPIO_V2_LINE_CHANGED_REQUESTED);
    return ret ? ERR_PTR(ret) : desc;
}
EXPORT_SYMBOL_GPL(gpiochip_request_own_desc);

void gpiochip_free_own_desc(struct gpio_desc *desc)
{
    gpiod_put(desc);
}
EXPORT_SYMBOL_GPL(gpiochip_free_own_desc);

static struct gpio_desc *gpiod_find_and_request(struct device *dev, struct fwnode_handle *node,
                                               const char *id, unsigned int index, enum gpiod_flags flags,
                                               const char *label, bool platform_lookup)
{
    unsigned long lookup = GPIO_LOOKUP_FLAGS_DEFAULT;
    struct gpio_desc *desc = ERR_PTR(-ENOENT);
    for (; !IS_ERR_OR_NULL(node); node = node->secondary) {
        if (is_software_node(node))
            desc = swnode_find_gpio(node, id, index, &lookup);
#ifdef CONFIG_ACPI
        else if (is_acpi_device_node(node))
            desc = acpi_find_gpio(to_acpi_device_node(node), id, index, &flags, &lookup);
#endif
        if (desc != ERR_PTR(-ENOENT)) break;
    }
    if (platform_lookup && desc == ERR_PTR(-ENOENT))
        desc = gpiod_find(dev, id, index, &lookup);
    if (IS_ERR(desc)) return desc;
    int ret = gpio_link_supplier(dev, desc->gdev);
    if (!ret) ret = gpiod_request_config(desc, label, lookup, flags);
    if (ret) {
        gpio_device_put(desc->gdev);
        return ERR_PTR(ret);
    }
    gpiod_line_state_notify(desc, GPIO_V2_LINE_CHANGED_REQUESTED);
    return desc;
}

struct gpio_desc *gpiod_get_index(struct device *dev, const char *id, unsigned int index,
                                  enum gpiod_flags flags)
{
    return gpiod_find_and_request(dev, dev ? dev_fwnode(dev) : NULL, id, index, flags,
                                  id ? id : dev ? dev_name(dev) : NULL, true);
}
EXPORT_SYMBOL_GPL(gpiod_get_index);

struct gpio_desc *fwnode_gpiod_get_index(struct fwnode_handle *node, const char *id, int index,
                                         enum gpiod_flags flags, const char *label)
{
    if (index < 0) return ERR_PTR(-EINVAL);
    return gpiod_find_and_request(NULL, node, id, index, flags, label, false);
}
EXPORT_SYMBOL_GPL(fwnode_gpiod_get_index);

int gpiod_set_consumer_name(struct gpio_desc *desc, const char *name)
{
    if (!desc) return 0;
    char *copy = name ? kstrdup(name, GFP_KERNEL) : NULL;
    if (name && !copy) return -ENOMEM;
    mutex_lock(&desc->mutex);
    kfree(desc->label);
    desc->label = copy;
    mutex_unlock(&desc->mutex);
    return 0;
}
EXPORT_SYMBOL_GPL(gpiod_set_consumer_name);

void gpiod_toggle_active_low(struct gpio_desc *desc)
{
    if (desc) change_bit(FLAG_ACTIVE_LOW, &desc->flags);
}
EXPORT_SYMBOL_GPL(gpiod_toggle_active_low);

void gpiod_put(struct gpio_desc *desc)
{
    if (IS_ERR_OR_NULL(desc)) return;
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    mutex_lock(&desc->mutex);
    bool released = desc->users && !--desc->users;
    if (released) {
        if (gc && gc->free) gc->free(gc, gpio_chip_hwgpio(desc));
        gpiod_clear_flags(desc);
        kfree(desc->label);
        clear_bit(FLAG_REQUESTED, &desc->flags);
        desc->label = NULL;
    }
    mutex_unlock(&desc->mutex);
    if (released) gpiod_line_state_notify(desc, GPIO_V2_LINE_CHANGED_RELEASED);
    srcu_read_unlock(&gdev->srcu, idx);
    gpio_device_put(gdev);
}
EXPORT_SYMBOL_GPL(gpiod_put);

struct gpio_desc *gpiod_get(struct device *dev, const char *id, enum gpiod_flags flags)
{
    return gpiod_get_index(dev, id, 0, flags);
}
EXPORT_SYMBOL_GPL(gpiod_get);

struct gpio_desc *gpiod_get_index_optional(struct device *dev, const char *id, unsigned int index,
                                           enum gpiod_flags flags)
{
    struct gpio_desc *desc = gpiod_get_index(dev, id, index, flags);
    return desc == ERR_PTR(-ENOENT) ? NULL : desc;
}
EXPORT_SYMBOL_GPL(gpiod_get_index_optional);

struct gpio_desc *gpiod_get_optional(struct device *dev, const char *id, enum gpiod_flags flags)
{
    return gpiod_get_index_optional(dev, id, 0, flags);
}
EXPORT_SYMBOL_GPL(gpiod_get_optional);

static void devm_gpiod_release(void *data) { gpiod_put(data); }

struct gpio_desc *devm_fwnode_gpiod_get_index(struct device *dev, struct fwnode_handle *node,
                                              const char *id, int index, enum gpiod_flags flags,
                                              const char *label)
{
    if (index < 0) return ERR_PTR(-EINVAL);
    struct gpio_desc *desc = gpiod_find_and_request(dev, node, id, index, flags, label, false);
    if (IS_ERR(desc)) return desc;
    int ret = devm_add_action_or_reset(dev, devm_gpiod_release, desc);
    return ret ? ERR_PTR(ret) : desc;
}
EXPORT_SYMBOL_GPL(devm_fwnode_gpiod_get_index);

struct gpio_desc *devm_gpiod_get_index(struct device *dev, const char *id, unsigned int index,
                                       enum gpiod_flags flags)
{
    struct gpio_desc *desc = gpiod_get_index(dev, id, index, flags);
    if (IS_ERR(desc)) return desc;
    int ret = devm_add_action_or_reset(dev, devm_gpiod_release, desc);
    return ret ? ERR_PTR(ret) : desc;
}
EXPORT_SYMBOL_GPL(devm_gpiod_get_index);

struct gpio_desc *devm_gpiod_get(struct device *dev, const char *id, enum gpiod_flags flags)
{
    return devm_gpiod_get_index(dev, id, 0, flags);
}
EXPORT_SYMBOL_GPL(devm_gpiod_get);

struct gpio_desc *devm_gpiod_get_index_optional(struct device *dev, const char *id,
                                                unsigned int index, enum gpiod_flags flags)
{
    struct gpio_desc *desc = devm_gpiod_get_index(dev, id, index, flags);
    return desc == ERR_PTR(-ENOENT) ? NULL : desc;
}
EXPORT_SYMBOL_GPL(devm_gpiod_get_index_optional);

struct gpio_desc *devm_gpiod_get_optional(struct device *dev, const char *id, enum gpiod_flags flags)
{
    return devm_gpiod_get_index_optional(dev, id, 0, flags);
}
EXPORT_SYMBOL_GPL(devm_gpiod_get_optional);

void devm_gpiod_put(struct device *dev, struct gpio_desc *desc)
{
    if (desc) devm_release_action(dev, devm_gpiod_release, desc);
}
EXPORT_SYMBOL_GPL(devm_gpiod_put);

int gpiod_set_config(struct gpio_desc *desc, unsigned long config)
{
    if (!desc) return 0;
    struct gpio_device *gdev = desc->gdev;
    int idx = srcu_read_lock(&gdev->srcu);
    struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
    int ret = !gc ? -ENODEV : !gc->set_config ? -ENOTSUPP :
              gc->set_config(gc, gpio_chip_hwgpio(desc), config);
    srcu_read_unlock(&gdev->srcu, idx);
    return ret;
}
EXPORT_SYMBOL_GPL(gpiod_set_config);

int gpiod_set_debounce(struct gpio_desc *desc, unsigned int debounce)
{
    return gpiod_set_config(desc, pinconf_to_config_packed(PIN_CONFIG_INPUT_DEBOUNCE, debounce));
}
EXPORT_SYMBOL_GPL(gpiod_set_debounce);

int gpiochip_generic_request(struct gpio_chip *gc, unsigned int offset)
{
#ifdef CONFIG_PINCTRL
    if (!list_empty(&gc->gpiodev->pin_ranges)) return pinctrl_gpio_request(gc, offset);
#else
    (void)gc; (void)offset;
#endif
    return 0;
}
EXPORT_SYMBOL_GPL(gpiochip_generic_request);

void gpiochip_generic_free(struct gpio_chip *gc, unsigned int offset)
{
#ifdef CONFIG_PINCTRL
    if (!list_empty(&gc->gpiodev->pin_ranges)) pinctrl_gpio_free(gc, offset);
#else
    (void)gc; (void)offset;
#endif
}
EXPORT_SYMBOL_GPL(gpiochip_generic_free);

int gpiochip_generic_config(struct gpio_chip *gc, unsigned int offset, unsigned long config)
{
#ifdef CONFIG_PINCTRL
    return pinctrl_gpio_set_config(gc, offset, config);
#else
    (void)gc; (void)offset; (void)config;
    return -ENOTSUPP;
#endif
}
EXPORT_SYMBOL_GPL(gpiochip_generic_config);

int gpiochip_add_pin_range(struct gpio_chip *gc, const char *name, unsigned int gpio_offset,
                           unsigned int pin_offset, unsigned int npins)
{
#ifdef CONFIG_PINCTRL
    if (!npins || gpio_offset >= gc->ngpio || npins > gc->ngpio - gpio_offset)
        return -EINVAL;
    struct gpio_pin_range *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry) return -ENOMEM;
    entry->range = (struct pinctrl_gpio_range) {
        .name = gc->gpiodev->label, .id = gpio_offset, .base = gc->base + gpio_offset,
        .pin_base = pin_offset, .npins = npins, .gc = gc,
    };
    entry->pctldev = pinctrl_find_and_add_gpio_range(name, &entry->range);
    if (IS_ERR(entry->pctldev)) {
        int ret = PTR_ERR(entry->pctldev);
        kfree(entry);
        return ret;
    }
    list_add_tail(&entry->node, &gc->gpiodev->pin_ranges);
#else
    (void)gc; (void)name; (void)gpio_offset; (void)pin_offset; (void)npins;
#endif
    return 0;
}
EXPORT_SYMBOL_GPL(gpiochip_add_pin_range);

void gpiochip_remove_pin_ranges(struct gpio_chip *gc)
{
#ifdef CONFIG_PINCTRL
    struct gpio_pin_range *entry, *next;
    list_for_each_entry_safe(entry, next, &gc->gpiodev->pin_ranges, node) {
        pinctrl_remove_gpio_range(entry->pctldev, &entry->range);
        list_del(&entry->node);
        kfree(entry);
    }
#else
    (void)gc;
#endif
}
EXPORT_SYMBOL_GPL(gpiochip_remove_pin_ranges);

struct gpio_descs *gpiod_get_array(struct device *dev, const char *id, enum gpiod_flags flags)
{
    int count = gpiod_count(dev, id);
    if (count < 0) return ERR_PTR(count);
    struct gpio_descs *array = kzalloc(sizeof(*array) + count * sizeof(array->desc[0]), GFP_KERNEL);
    if (!array) return ERR_PTR(-ENOMEM);
    while (array->ndescs < (unsigned int)count) {
        struct gpio_desc *desc = gpiod_get_index(dev, id, array->ndescs, flags);
        if (IS_ERR(desc)) {
            gpiod_put_array(array);
            return ERR_CAST(desc);
        }
        array->desc[array->ndescs++] = desc;
    }
    return array;
}
EXPORT_SYMBOL_GPL(gpiod_get_array);

struct gpio_descs *gpiod_get_array_optional(struct device *dev, const char *id, enum gpiod_flags flags)
{
    struct gpio_descs *array = gpiod_get_array(dev, id, flags);
    return array == ERR_PTR(-ENOENT) ? NULL : array;
}
EXPORT_SYMBOL_GPL(gpiod_get_array_optional);

void gpiod_put_array(struct gpio_descs *array)
{
    if (!array) return;
    while (array->ndescs) gpiod_put(array->desc[--array->ndescs]);
    kfree(array);
}
EXPORT_SYMBOL_GPL(gpiod_put_array);

static void devm_gpiod_release_array(void *data)
{
    gpiod_put_array(data);
}

struct gpio_descs *devm_gpiod_get_array(struct device *dev, const char *id, enum gpiod_flags flags)
{
    struct gpio_descs *array = gpiod_get_array(dev, id, flags);
    if (IS_ERR(array)) return array;
    int ret = devm_add_action_or_reset(dev, devm_gpiod_release_array, array);
    return ret ? ERR_PTR(ret) : array;
}
EXPORT_SYMBOL_GPL(devm_gpiod_get_array);

struct gpio_descs *devm_gpiod_get_array_optional(struct device *dev, const char *id, enum gpiod_flags flags)
{
    struct gpio_descs *array = devm_gpiod_get_array(dev, id, flags);
    return array == ERR_PTR(-ENOENT) ? NULL : array;
}
EXPORT_SYMBOL_GPL(devm_gpiod_get_array_optional);

void devm_gpiod_put_array(struct device *dev, struct gpio_descs *array)
{
    if (array) devm_release_action(dev, devm_gpiod_release_array, array);
}
EXPORT_SYMBOL_GPL(devm_gpiod_put_array);

/* Reindex packed logical bits for a consecutive run on one controller. */
static int gpio_array_values(unsigned int count, struct gpio_desc **descs, unsigned long *values,
                             bool set, bool raw, bool can_sleep)
{
    if (!descs || !values) return -EINVAL;
    for (unsigned int base = 0; base < count; ) {
        if (IS_ERR_OR_NULL(descs[base])) return -EINVAL;
        struct gpio_device *gdev = descs[base]->gdev;
        int idx = srcu_read_lock(&gdev->srcu);
        struct gpio_chip *gc = srcu_dereference(gdev->chip, &gdev->srcu);
        if (!gc) {
            srcu_read_unlock(&gdev->srcu, idx);
            return -ENODEV;
        }
        unsigned int end = base;
        while (end < count && !IS_ERR_OR_NULL(descs[end]) && descs[end]->gdev == gdev) ++end;
        unsigned long scratch[2 * BITS_TO_LONGS(64)] = { 0 };
        unsigned int words = BITS_TO_LONGS(gdev->ngpio);
        unsigned long *mask = scratch;
        int ret = 0;
        if (words * 2 > ARRAY_SIZE(scratch))
            mask = kcalloc(words * 2, sizeof(*mask), can_sleep ? GFP_KERNEL : GFP_ATOMIC);
        if (!mask) {
            srcu_read_unlock(&gdev->srcu, idx);
            return -ENOMEM;
        }
        unsigned long *bits = mask + words;
        for (unsigned int i = base; i < end; ++i) {
            struct gpio_desc *d = descs[i];
            int off = gpio_chip_hwgpio(d);
            if (set && !raw && (test_bit(FLAG_OPEN_DRAIN, &d->flags) ||
                                test_bit(FLAG_OPEN_SOURCE, &d->flags))) {
                ret = gpiod_direction_output(d, test_bit(i, values));
                if (ret) break;
                continue;
            }
            __set_bit(off, mask);
            if (set) assign_bit(off, bits, test_bit(i, values) ^ (!raw && gpiod_is_active_low(d)));
        }
        if (!ret && !bitmap_empty(mask, gc->ngpio)) {
            if (set && gc->set_multiple) gc->set_multiple(gc, mask, bits);
            else if (!set && gc->get_multiple) ret = gc->get_multiple(gc, mask, bits);
            else if (set ? !gc->set : !gc->get) ret = -EIO;
            else {
                for (unsigned int off = 0; off < gc->ngpio; ++off) {
                    if (!test_bit(off, mask)) continue;
                    if (set) gc->set(gc, off, test_bit(off, bits));
                    else {
                        int value = gc->get(gc, off);
                        if (value < 0) { ret = value; break; }
                        assign_bit(off, bits, value != 0);
                    }
                }
            }
        }
        if (!set && !ret) {
            for (unsigned int i = base; i < end; ++i) {
                bool high = test_bit(gpio_chip_hwgpio(descs[i]), bits);
                assign_bit(i, values, high ^ (!raw && gpiod_is_active_low(descs[i])));
            }
        }
        if (mask != scratch) kfree(mask);
        srcu_read_unlock(&gdev->srcu, idx);
        if (ret) return ret;
        base = end;
    }
    return 0;
}

#define GPIO_ARRAY_ACCESSOR(fn, write, raw, sleep)                                  \
    int fn(unsigned int n, struct gpio_desc **descs, struct gpio_array *info,        \
           unsigned long *values)                                                    \
    {                                                                                \
        (void)info;                                                                  \
        return gpio_array_values(n, descs, values, write, raw, sleep);                \
    }                                                                                \
    EXPORT_SYMBOL_GPL(fn)
GPIO_ARRAY_ACCESSOR(gpiod_get_array_value, false, false, false);
GPIO_ARRAY_ACCESSOR(gpiod_get_array_value_cansleep, false, false, true);
GPIO_ARRAY_ACCESSOR(gpiod_set_array_value, true, false, false);
GPIO_ARRAY_ACCESSOR(gpiod_set_array_value_cansleep, true, false, true);
GPIO_ARRAY_ACCESSOR(gpiod_get_raw_array_value, false, true, false);
GPIO_ARRAY_ACCESSOR(gpiod_get_raw_array_value_cansleep, false, true, true);
GPIO_ARRAY_ACCESSOR(gpiod_set_raw_array_value, true, true, false);
GPIO_ARRAY_ACCESSOR(gpiod_set_raw_array_value_cansleep, true, true, true);
#undef GPIO_ARRAY_ACCESSOR
