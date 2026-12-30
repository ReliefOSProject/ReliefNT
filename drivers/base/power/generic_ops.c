/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/device.h>
#include <linux/export.h>
#include <linux/pm_runtime.h>

#define GENERIC_PM_OP(op)                                                   \
    int pm_generic_##op(struct device *dev)                                  \
    {                                                                       \
        const struct dev_pm_ops *ops = dev->driver ? dev->driver->pm : NULL; \
        return ops && ops->op ? ops->op(dev) : 0;                            \
    }                                                                       \
    EXPORT_SYMBOL_GPL(pm_generic_##op)
GENERIC_PM_OP(prepare);
GENERIC_PM_OP(suspend);
GENERIC_PM_OP(resume);
GENERIC_PM_OP(freeze);
GENERIC_PM_OP(thaw);
GENERIC_PM_OP(poweroff);
GENERIC_PM_OP(restore);
GENERIC_PM_OP(suspend_late);
GENERIC_PM_OP(resume_early);
GENERIC_PM_OP(freeze_late);
GENERIC_PM_OP(thaw_early);
GENERIC_PM_OP(poweroff_late);
GENERIC_PM_OP(restore_early);
GENERIC_PM_OP(suspend_noirq);
GENERIC_PM_OP(resume_noirq);
GENERIC_PM_OP(freeze_noirq);
GENERIC_PM_OP(thaw_noirq);
GENERIC_PM_OP(poweroff_noirq);
GENERIC_PM_OP(restore_noirq);
GENERIC_PM_OP(runtime_idle);
GENERIC_PM_OP(runtime_suspend);
GENERIC_PM_OP(runtime_resume);

void pm_generic_complete(struct device *dev)
{
    const struct dev_pm_ops *ops = dev->driver ? dev->driver->pm : NULL;
    if (ops && ops->complete) ops->complete(dev);
    pm_request_idle(dev);
}
EXPORT_SYMBOL_GPL(pm_generic_complete);
