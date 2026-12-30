/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_GPIO_PROPERTY_H
#define __LINUX_GPIO_PROPERTY_H
#include <linux/property.h>
#define PROPERTY_ENTRY_GPIO(name, chip, offset, flags) \
    PROPERTY_ENTRY_REF(name, chip, offset, flags)
extern const struct software_node swnode_gpio_undefined;
#endif
