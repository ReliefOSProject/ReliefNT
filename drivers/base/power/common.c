/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/pm_domain.h>

void dev_pm_domain_set(struct device *dev, struct dev_pm_domain *pd)
{
    unsigned long irqflags;
    spin_lock_irqsave(&dev->power.lock, irqflags);
    dev->pm_domain = pd;
    spin_unlock_irqrestore(&dev->power.lock, irqflags);
}
EXPORT_SYMBOL_GPL(dev_pm_domain_set);

int dev_pm_domain_attach(struct device *dev, bool power_on)
{
    if (dev->pm_domain) return 0;
#ifdef CONFIG_ACPI
    int ret = acpi_dev_pm_attach(dev, power_on);
    if (ret < 0) return ret;
#else
    (void)power_on;
#endif
    return 0;
}
EXPORT_SYMBOL_GPL(dev_pm_domain_attach);

void dev_pm_domain_detach(struct device *dev, bool power_off)
{
    if (dev->pm_domain && dev->pm_domain->detach)
        dev->pm_domain->detach(dev, power_off);
}
EXPORT_SYMBOL_GPL(dev_pm_domain_detach);

int dev_pm_domain_set_performance_state(struct device *dev, unsigned int state)
{
    if (dev->pm_domain && dev->pm_domain->set_performance_state)
        return dev->pm_domain->set_performance_state(dev, state);
    return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(dev_pm_domain_set_performance_state);
