/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_PINCTRL_PINCTRL_H
#define __LINUX_PINCTRL_PINCTRL_H
#include <linux/device.h>

struct gpio_chip;
struct pinctrl_dev;
struct pinmux_ops;
struct pinconf_ops;
struct seq_file;
struct device_node;
struct pinctrl_map;
struct pingroup {
    const char *name;
    const unsigned int *pins;
    size_t npins;
};
struct pinfunction {
    const char *name;
    const char *const *groups;
    size_t ngroups;
};
#define PINCTRL_PINGROUP(n, p, s) { .name = (n), .pins = (p), .npins = (s) }
#define PINCTRL_PINFUNCTION(n, g, s) { .name = (n), .groups = (g), .ngroups = (s) }
struct pinctrl_pin_desc {
    unsigned int number;
    const char *name;
    void *drv_data;
};
#define PINCTRL_PIN(n, label) { .number = (n), .name = (label) }
#define PINCTRL_PIN_ANON(n) { .number = (n) }
struct pinctrl_gpio_range {
    struct list_head node;
    const char *name;
    unsigned int id, base, pin_base, npins;
    const unsigned int *pins;
    struct gpio_chip *gc;
};
struct pinctrl_ops {
    int (*get_groups_count)(struct pinctrl_dev *);
    const char *(*get_group_name)(struct pinctrl_dev *, unsigned int);
    int (*get_group_pins)(struct pinctrl_dev *, unsigned int, const unsigned int **, unsigned int *);
    void (*pin_dbg_show)(struct pinctrl_dev *, struct seq_file *, unsigned int);
    int (*dt_node_to_map)(struct pinctrl_dev *, struct device_node *, struct pinctrl_map **, unsigned int *);
    void (*dt_free_map)(struct pinctrl_dev *, struct pinctrl_map *, unsigned int);
};
struct pinctrl_desc {
    const char *name;
    const struct pinctrl_pin_desc *pins;
    unsigned int npins;
    const struct pinctrl_ops *pctlops;
    const struct pinmux_ops *pmxops;
    const struct pinconf_ops *confops;
    struct module *owner;
    bool link_consumers;
};
int pinctrl_register_and_init(struct pinctrl_desc *desc, struct device *dev, void *data,
                              struct pinctrl_dev **pctldev);
int pinctrl_enable(struct pinctrl_dev *pctldev);
struct pinctrl_dev *pinctrl_register(struct pinctrl_desc *desc, struct device *dev, void *data);
void pinctrl_unregister(struct pinctrl_dev *pctldev);
int devm_pinctrl_register_and_init(struct device *dev, struct pinctrl_desc *desc, void *data,
                                   struct pinctrl_dev **pctldev);
struct pinctrl_dev *devm_pinctrl_register(struct device *dev, struct pinctrl_desc *desc, void *data);
void devm_pinctrl_unregister(struct device *dev, struct pinctrl_dev *pctldev);
const char *pinctrl_dev_get_name(struct pinctrl_dev *pctldev);
const char *pinctrl_dev_get_devname(struct pinctrl_dev *pctldev);
void *pinctrl_dev_get_drvdata(struct pinctrl_dev *pctldev);
void pinctrl_add_gpio_range(struct pinctrl_dev *pctldev, struct pinctrl_gpio_range *range);
void pinctrl_add_gpio_ranges(struct pinctrl_dev *pctldev, struct pinctrl_gpio_range *ranges,
                             unsigned int nranges);
void pinctrl_remove_gpio_range(struct pinctrl_dev *pctldev, struct pinctrl_gpio_range *range);
struct pinctrl_dev *pinctrl_find_and_add_gpio_range(const char *devname,
                                                    struct pinctrl_gpio_range *range);
#endif
