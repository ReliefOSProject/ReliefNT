/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __POWER_SUPPLY_INTERNAL_H
#define __POWER_SUPPLY_INTERNAL_H
#include <linux/power_supply.h>
extern const struct attribute_group *power_supply_attr_groups[];
void power_supply_init_attrs(void);
int power_supply_uevent(const struct device *dev, struct kobj_uevent_env *env);
bool psy_has_property(const struct power_supply_desc *desc, enum power_supply_property prop);
#endif
