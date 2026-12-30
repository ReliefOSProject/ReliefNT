/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PM_DOMAIN_H
#define _LINUX_PM_DOMAIN_H
#include <linux/device.h>
#include <linux/pm.h>
int dev_pm_domain_set_performance_state(struct device *dev, unsigned int state);
#endif
