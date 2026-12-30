/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/gpio/driver.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/pinconf.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/xarray.h>

struct pin_desc {
    const struct pinctrl_pin_desc *pin;
    const char *gpio_owner;
    const char *mux_owner;
    unsigned int mux_usecount;
};

struct pinctrl_dev {
    struct list_head node;
    struct pinctrl_desc *desc;
    struct device *dev;
    void *driver_data;
    struct list_head gpio_ranges;
    struct xarray pin_desc_tree;
    struct mutex mutex;
    struct pin_desc pins[];
};

static DEFINE_MUTEX(pinctrldev_list_mutex);
static LIST_HEAD(pinctrldev_list);

void *pinctrl_dev_get_drvdata(struct pinctrl_dev *pctldev) { return pctldev->driver_data; }
const char *pinctrl_dev_get_name(struct pinctrl_dev *pctldev) { return pctldev->desc->name; }
const char *pinctrl_dev_get_devname(struct pinctrl_dev *pctldev) { return dev_name(pctldev->dev); }
EXPORT_SYMBOL_GPL(pinctrl_dev_get_drvdata);
EXPORT_SYMBOL_GPL(pinctrl_dev_get_name);
EXPORT_SYMBOL_GPL(pinctrl_dev_get_devname);

/** @brief Validate and index all physical pin IDs before publishing a controller. */
int pinctrl_register_and_init(struct pinctrl_desc *desc, struct device *dev, void *data,
                              struct pinctrl_dev **result)
{
    if (!desc || !desc->name || !dev || !result || (desc->npins && !desc->pins) ||
        !desc->pctlops || !desc->pctlops->get_groups_count || !desc->pctlops->get_group_name)
        return -EINVAL;
    const struct pinmux_ops *pmx = desc->pmxops;
    if (pmx && (!pmx->get_functions_count || !pmx->get_function_name ||
                !pmx->get_function_groups || !pmx->set_mux)) return -EINVAL;
    struct pinctrl_dev *pctl = kzalloc(sizeof(*pctl) + desc->npins * sizeof(*pctl->pins), GFP_KERNEL);
    if (!pctl) return -ENOMEM;
    pctl->desc = desc;
    pctl->dev = dev;
    pctl->driver_data = data;
    INIT_LIST_HEAD(&pctl->node);
    INIT_LIST_HEAD(&pctl->gpio_ranges);
    mutex_init(&pctl->mutex);
    xa_init(&pctl->pin_desc_tree);
    for (unsigned int i = 0; i < desc->npins; ++i) {
        pctl->pins[i].pin = &desc->pins[i];
        int ret = xa_insert(&pctl->pin_desc_tree, desc->pins[i].number, &pctl->pins[i], GFP_KERNEL);
        if (ret) {
            xa_destroy(&pctl->pin_desc_tree);
            kfree(pctl);
            return ret;
        }
    }
    *result = pctl;
    return 0;
}
EXPORT_SYMBOL_GPL(pinctrl_register_and_init);

int pinctrl_enable(struct pinctrl_dev *pctl)
{
    mutex_lock(&pinctrldev_list_mutex);
    int ret = list_empty(&pctl->node) ? 0 : -EBUSY;
    if (!ret) list_add_tail(&pctl->node, &pinctrldev_list);
    mutex_unlock(&pinctrldev_list_mutex);
    return ret;
}
EXPORT_SYMBOL_GPL(pinctrl_enable);

void pinctrl_unregister(struct pinctrl_dev *pctl)
{
    if (!pctl) return;
    mutex_lock(&pinctrldev_list_mutex);
    list_del_init(&pctl->node);
    mutex_lock(&pctl->mutex);
    struct pinctrl_gpio_range *range, *next;
    list_for_each_entry_safe(range, next, &pctl->gpio_ranges, node)
        list_del_init(&range->node);
    mutex_unlock(&pinctrldev_list_mutex);
    xa_destroy(&pctl->pin_desc_tree);
    mutex_unlock(&pctl->mutex);
    kfree(pctl);
}
EXPORT_SYMBOL_GPL(pinctrl_unregister);

struct pinctrl_dev *pinctrl_register(struct pinctrl_desc *desc, struct device *dev, void *data)
{
    struct pinctrl_dev *pctl;
    int ret = pinctrl_register_and_init(desc, dev, data, &pctl);
    if (ret) return ERR_PTR(ret);
    ret = pinctrl_enable(pctl);
    if (ret) pinctrl_unregister(pctl);
    return ret ? ERR_PTR(ret) : pctl;
}
EXPORT_SYMBOL_GPL(pinctrl_register);

static void devm_pinctrl_release(void *data) { pinctrl_unregister(data); }

int devm_pinctrl_register_and_init(struct device *dev, struct pinctrl_desc *desc, void *data,
                                   struct pinctrl_dev **result)
{
    int ret = pinctrl_register_and_init(desc, dev, data, result);
    if (ret) return ret;
    ret = devm_add_action_or_reset(dev, devm_pinctrl_release, *result);
    if (ret) *result = NULL;
    return ret;
}
EXPORT_SYMBOL_GPL(devm_pinctrl_register_and_init);

struct pinctrl_dev *devm_pinctrl_register(struct device *dev, struct pinctrl_desc *desc, void *data)
{
    struct pinctrl_dev *pctl;
    int ret = devm_pinctrl_register_and_init(dev, desc, data, &pctl);
    if (ret) return ERR_PTR(ret);
    ret = pinctrl_enable(pctl);
    if (ret) devm_pinctrl_unregister(dev, pctl);
    return ret ? ERR_PTR(ret) : pctl;
}
EXPORT_SYMBOL_GPL(devm_pinctrl_register);

void devm_pinctrl_unregister(struct device *dev, struct pinctrl_dev *pctl)
{
    devm_release_action(dev, devm_pinctrl_release, pctl);
}
EXPORT_SYMBOL_GPL(devm_pinctrl_unregister);

void pinctrl_add_gpio_range(struct pinctrl_dev *pctl, struct pinctrl_gpio_range *range)
{
    mutex_lock(&pctl->mutex);
    list_add_tail(&range->node, &pctl->gpio_ranges);
    mutex_unlock(&pctl->mutex);
}
EXPORT_SYMBOL_GPL(pinctrl_add_gpio_range);

void pinctrl_add_gpio_ranges(struct pinctrl_dev *pctl, struct pinctrl_gpio_range *ranges,
                             unsigned int nranges)
{
    for (unsigned int i = 0; i < nranges; ++i)
        pinctrl_add_gpio_range(pctl, &ranges[i]);
}
EXPORT_SYMBOL_GPL(pinctrl_add_gpio_ranges);

void pinctrl_remove_gpio_range(struct pinctrl_dev *pctl, struct pinctrl_gpio_range *range)
{
    mutex_lock(&pinctrldev_list_mutex);
    if (!list_empty(&range->node)) {
        mutex_lock(&pctl->mutex);
        list_del_init(&range->node);
        mutex_unlock(&pctl->mutex);
    }
    mutex_unlock(&pinctrldev_list_mutex);
}
EXPORT_SYMBOL_GPL(pinctrl_remove_gpio_range);

struct pinctrl_dev *pinctrl_find_and_add_gpio_range(const char *devname,
                                                    struct pinctrl_gpio_range *range)
{
    struct pinctrl_dev *pctl;
    mutex_lock(&pinctrldev_list_mutex);
    list_for_each_entry(pctl, &pinctrldev_list, node) {
        if (strcmp(devname, dev_name(pctl->dev))) continue;
        pinctrl_add_gpio_range(pctl, range);
        mutex_unlock(&pinctrldev_list_mutex);
        return pctl;
    }
    mutex_unlock(&pinctrldev_list_mutex);
    return ERR_PTR(-EPROBE_DEFER);
}
EXPORT_SYMBOL_GPL(pinctrl_find_and_add_gpio_range);

/* The provider mutex remains locked until the consumer finishes its operation.
 * A sparse range can map GPIO offsets to an arbitrary pin array. */
static struct pinctrl_dev *pinctrl_get_device_gpio_range(struct gpio_chip *gc, unsigned int offset,
                                                         struct pinctrl_gpio_range **result,
                                                         unsigned int *pin)
{
    if (offset >= gc->ngpio) return NULL;
    struct pinctrl_dev *pctl;
    struct pinctrl_gpio_range *range;
    mutex_lock(&pinctrldev_list_mutex);
    list_for_each_entry(pctl, &pinctrldev_list, node) {
        mutex_lock(&pctl->mutex);
        list_for_each_entry(range, &pctl->gpio_ranges, node) {
            if (range->gc && range->gc != gc) continue;
            unsigned int index = gc->base + offset - range->base;
            if (index >= range->npins) continue;
            *pin = range->pins ? range->pins[index] : range->pin_base + index;
            *result = range;
            mutex_unlock(&pinctrldev_list_mutex);
            return pctl;
        }
        mutex_unlock(&pctl->mutex);
    }
    mutex_unlock(&pinctrldev_list_mutex);
    return NULL;
}

bool pinctrl_gpio_can_use_line(struct gpio_chip *gc, unsigned int offset)
{
    struct pinctrl_gpio_range *range;
    unsigned int pin;
    struct pinctrl_dev *pctl = pinctrl_get_device_gpio_range(gc, offset, &range, &pin);
    if (!pctl) return true;
    struct pin_desc *desc = xa_load(&pctl->pin_desc_tree, pin);
    const struct pinmux_ops *ops = pctl->desc->pmxops;
    bool available = desc && !desc->gpio_owner && (!ops || !ops->strict || !desc->mux_owner);
    mutex_unlock(&pctl->mutex);
    return available;
}
EXPORT_SYMBOL_GPL(pinctrl_gpio_can_use_line);

int pinctrl_gpio_request(struct gpio_chip *gc, unsigned int offset)
{
    struct pinctrl_gpio_range *range;
    unsigned int pin;
    struct pinctrl_dev *pctl = pinctrl_get_device_gpio_range(gc, offset, &range, &pin);
    if (!pctl) return -EPROBE_DEFER;
    struct pin_desc *desc = xa_load(&pctl->pin_desc_tree, pin);
    const struct pinmux_ops *ops = pctl->desc->pmxops;
    int ret = 0;
    if (!desc) ret = -EINVAL;
    else if (desc->gpio_owner || (ops && ops->strict && desc->mux_owner)) ret = -EBUSY;
    else {
        if (ops && ops->gpio_request_enable) ret = ops->gpio_request_enable(pctl, range, pin);
        else if (ops && ops->request) ret = ops->request(pctl, pin);
        if (!ret) desc->gpio_owner = range->name ? range->name : dev_name(pctl->dev);
    }
    mutex_unlock(&pctl->mutex);
    return ret;
}
EXPORT_SYMBOL_GPL(pinctrl_gpio_request);

void pinctrl_gpio_free(struct gpio_chip *gc, unsigned int offset)
{
    struct pinctrl_gpio_range *range;
    unsigned int pin;
    struct pinctrl_dev *pctl = pinctrl_get_device_gpio_range(gc, offset, &range, &pin);
    if (!pctl) return;
    struct pin_desc *desc = xa_load(&pctl->pin_desc_tree, pin);
    const struct pinmux_ops *ops = pctl->desc->pmxops;
    if (desc && desc->gpio_owner) {
        if (ops && ops->gpio_disable_free) ops->gpio_disable_free(pctl, range, pin);
        else if (ops && ops->free) ops->free(pctl, pin);
        desc->gpio_owner = NULL;
    }
    mutex_unlock(&pctl->mutex);
}
EXPORT_SYMBOL_GPL(pinctrl_gpio_free);

static int pinctrl_gpio_direction(struct gpio_chip *gc, unsigned int offset, bool input)
{
    struct pinctrl_gpio_range *range;
    unsigned int pin;
    struct pinctrl_dev *pctl = pinctrl_get_device_gpio_range(gc, offset, &range, &pin);
    if (!pctl) return -EPROBE_DEFER;
    const struct pinmux_ops *ops = pctl->desc->pmxops;
    int ret = ops && ops->gpio_set_direction ? ops->gpio_set_direction(pctl, range, pin, input) : 0;
    mutex_unlock(&pctl->mutex);
    return ret;
}

int pinctrl_gpio_direction_input(struct gpio_chip *gc, unsigned int offset)
{
    return pinctrl_gpio_direction(gc, offset, true);
}
EXPORT_SYMBOL_GPL(pinctrl_gpio_direction_input);

int pinctrl_gpio_direction_output(struct gpio_chip *gc, unsigned int offset)
{
    return pinctrl_gpio_direction(gc, offset, false);
}
EXPORT_SYMBOL_GPL(pinctrl_gpio_direction_output);

int pinctrl_gpio_set_config(struct gpio_chip *gc, unsigned int offset, unsigned long config)
{
    struct pinctrl_gpio_range *range;
    unsigned int pin;
    struct pinctrl_dev *pctl = pinctrl_get_device_gpio_range(gc, offset, &range, &pin);
    if (!pctl) return -EPROBE_DEFER;
    const struct pinconf_ops *ops = pctl->desc->confops;
    int ret = ops && ops->pin_config_set ? ops->pin_config_set(pctl, pin, &config, 1) : -ENOTSUPP;
    mutex_unlock(&pctl->mutex);
    return ret;
}
EXPORT_SYMBOL_GPL(pinctrl_gpio_set_config);
