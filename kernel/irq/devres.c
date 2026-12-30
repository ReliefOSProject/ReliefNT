/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/irqdomain.h>
#include "internals.h"

struct irq_devres {
    unsigned int irq;
    void *dev_id;
};

static void devm_irq_release(struct device *dev, void *res)
{
    (void)dev;
    struct irq_devres *entry = res;
    free_irq(entry->irq, entry->dev_id);
}

static int devm_irq_match(struct device *dev, void *res, void *data)
{
    (void)dev;
    struct irq_devres *entry = res, *key = data;
    return entry->irq == key->irq && entry->dev_id == key->dev_id;
}

/* Pin a removable interrupt controller until the consumer releases its
 * action. A mapping may disappear between firmware lookup and probe. */
static int irq_link_supplier(struct device *dev, unsigned int irq)
{
    if (dev->links.status != DL_DEV_PROBING && dev->links.status != DL_DEV_DRIVER_BOUND)
        return 0;
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *desc = irq_desc_lookup(irq);
    struct irq_domain *domain = desc && !desc->retiring ? desc->irq_data.domain : NULL;
    struct device *supplier = domain && domain->pm_dev ? get_device(domain->pm_dev) : NULL;
    spin_unlock_irqrestore(&irq_lock, flags);
    if (!supplier)
        return 0;
    int ret = 0;
    if (supplier != dev && supplier->bus) {
        struct device_link *link = device_link_add(dev, supplier, DL_FLAG_AUTOPROBE_CONSUMER);
        if (!link || (link->status != DL_STATE_ACTIVE && link->status != DL_STATE_CONSUMER_PROBE))
            ret = -EPROBE_DEFER;
        spin_lock_irqsave(&irq_lock, flags);
        desc = irq_desc_lookup(irq);
        if (!desc || desc->retiring || desc->irq_data.domain != domain)
            ret = -EPROBE_DEFER;
        spin_unlock_irqrestore(&irq_lock, flags);
    }
    put_device(supplier);
    return ret;
}

int devm_request_threaded_irq(struct device *dev, unsigned int irq, irq_handler_t handler,
                              irq_handler_t thread_fn, unsigned long flags,
                              const char *name, void *dev_id)
{
    if (!dev) return -EINVAL;
    struct irq_devres *entry = devres_alloc(devm_irq_release, sizeof(*entry), GFP_KERNEL);
    if (!entry) return -ENOMEM;
    int rc = irq_link_supplier(dev, irq);
    if (!rc)
        rc = request_threaded_irq(irq, handler, thread_fn, flags, name, dev_id);
    if (rc) {
        devres_free(entry);
        return rc;
    }
    *entry = (struct irq_devres){ .irq = irq, .dev_id = dev_id };
    devres_add(dev, entry);
    return 0;
}
EXPORT_SYMBOL(devm_request_threaded_irq);

void devm_free_irq(struct device *dev, unsigned int irq, void *dev_id)
{
    struct irq_devres key = { .irq = irq, .dev_id = dev_id };
    devres_release(dev, devm_irq_release, devm_irq_match, &key);
}
EXPORT_SYMBOL(devm_free_irq);
