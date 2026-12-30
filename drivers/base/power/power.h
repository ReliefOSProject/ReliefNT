/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _BASE_POWER_POWER_H
#define _BASE_POWER_POWER_H
#include <linux/pm_runtime.h>
void pm_runtime_init(struct device *dev);
void pm_runtime_remove(struct device *dev);
void pm_runtime_reinit(struct device *dev);
int rpm_get_suppliers(struct device *dev);
void rpm_put_suppliers(struct device *dev);
int dpm_sysfs_add(struct device *dev);
void dpm_sysfs_remove(struct device *dev);
u64 pm_runtime_active_time(struct device *dev);
#endif
