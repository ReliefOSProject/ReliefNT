/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_PINCTRL_PINCONF_H
#define __LINUX_PINCTRL_PINCONF_H
#include <linux/pinctrl/pinctrl.h>
struct pinconf_ops {
    bool is_generic;
    int (*pin_config_get)(struct pinctrl_dev *, unsigned int, unsigned long *);
    int (*pin_config_set)(struct pinctrl_dev *, unsigned int, unsigned long *, unsigned int);
    int (*pin_config_group_get)(struct pinctrl_dev *, unsigned int, unsigned long *);
    int (*pin_config_group_set)(struct pinctrl_dev *, unsigned int, unsigned long *, unsigned int);
};
#endif
