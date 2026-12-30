/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/gpio/property.h>
#include <linux/init.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include "gpiolib.h"

const struct software_node swnode_gpio_undefined = { .name = "swnode-gpio-undefined" };
EXPORT_SYMBOL_GPL(swnode_gpio_undefined);

static int __init swnode_gpio_init(void)
{
    return software_node_register(&swnode_gpio_undefined);
}
subsys_initcall(swnode_gpio_init);

/** @brief Select the first property spelling supported by a firmware node. */
int gpio_prop_name(const struct fwnode_handle *node, const char *id, char *name, size_t size)
{
    const char *suffix[] = { "gpios", "gpio" };
    for (unsigned int i = 0; i < ARRAY_SIZE(suffix); ++i) {
        int n = snprintf(name, size, "%s%s%s", id ? id : "", id ? "-" : "", suffix[i]);
        if (n < 0 || (size_t)n >= size) return -EINVAL;
        if (fwnode_property_present(node, name)) return 0;
    }
    return -ENOENT;
}

int gpio_count_references(const struct fwnode_handle *node, const char *id, unsigned int nargs)
{
    char name[128];
    int ret = gpio_prop_name(node, id, name, sizeof(name));
    if (ret) return ret;
    for (int i = 0; ; i++) {
        struct fwnode_reference_args ref;
        ret = fwnode_property_get_reference_args(node, name, NULL, nargs, i, &ref);
        if (ret) return ret == -ENOENT && i ? i : ret;
        fwnode_handle_put(ref.fwnode);
    }
}

struct gpio_desc *swnode_find_gpio(const struct fwnode_handle *node, const char *id,
                                    unsigned int index, unsigned long *flags)
{
    struct fwnode_reference_args ref;
    char name[128];
    int ret = gpio_prop_name(node, id, name, sizeof(name));
    if (ret) return ERR_PTR(ret);
    ret = fwnode_property_get_reference_args(node, name, NULL, 2, index, &ref);
    if (ret) return ERR_PTR(ret);

    const struct software_node *chip = to_software_node(ref.fwnode);
    struct gpio_desc *desc = ERR_PTR(-EINVAL);
    if (chip && chip->name && ref.args[0] <= UINT16_MAX) {
        if (!strcmp(chip->name, swnode_gpio_undefined.name)) {
            desc = ERR_PTR(-ENOENT);
        } else {
            struct gpio_device *gdev = gpio_device_find_by_label(chip->name);
            if (gdev) {
                desc = gpio_device_get_desc(gdev, ref.args[0]);
                if (IS_ERR(desc)) gpio_device_put(gdev);
                else *flags = ref.args[1];
            } else {
                desc = ERR_PTR(-EPROBE_DEFER);
            }
        }
    }
    fwnode_handle_put(ref.fwnode);
    return desc;
}
