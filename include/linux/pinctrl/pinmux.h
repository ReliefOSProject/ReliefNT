/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_PINCTRL_PINMUX_H
#define __LINUX_PINCTRL_PINMUX_H
#include <linux/pinctrl/pinctrl.h>
struct pinmux_ops {
    int (*request)(struct pinctrl_dev *, unsigned int);
    int (*free)(struct pinctrl_dev *, unsigned int);
    int (*get_functions_count)(struct pinctrl_dev *);
    const char *(*get_function_name)(struct pinctrl_dev *, unsigned int);
    int (*get_function_groups)(struct pinctrl_dev *, unsigned int, const char *const **, unsigned int *);
    int (*set_mux)(struct pinctrl_dev *, unsigned int, unsigned int);
    int (*gpio_request_enable)(struct pinctrl_dev *, struct pinctrl_gpio_range *, unsigned int);
    void (*gpio_disable_free)(struct pinctrl_dev *, struct pinctrl_gpio_range *, unsigned int);
    int (*gpio_set_direction)(struct pinctrl_dev *, struct pinctrl_gpio_range *, unsigned int, bool);
    bool strict;
};
#endif
