/* SPDX-License-Identifier: Apache-2.0 */
#include "internals.h"

int irq_set_chip(unsigned int irq, const struct irq_chip *chip)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    int rc = !d || d->retiring ? -EINVAL : d->action || d->draining ? -EBUSY : 0;
    if (!rc) d->irq_data.chip = chip;
    spin_unlock_irqrestore(&irq_lock, flags);
    return rc;
}
EXPORT_SYMBOL(irq_set_chip);

int irq_set_chip_data(unsigned int irq, void *data)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    int rc = !d || d->retiring ? -EINVAL : d->action || d->draining ? -EBUSY : 0;
    if (!rc) d->irq_data.chip_data = data;
    spin_unlock_irqrestore(&irq_lock, flags);
    return rc;
}
EXPORT_SYMBOL(irq_set_chip_data);

void irq_mask_desc(struct irq_desc *d)
{
    if (d->irq_data.chip && d->irq_data.chip->irq_mask)
        d->irq_data.chip->irq_mask(&d->irq_data);
}

void irq_unmask_desc(struct irq_desc *d)
{
    if (d->irq_data.chip && d->irq_data.chip->irq_unmask)
        d->irq_data.chip->irq_unmask(&d->irq_data);
}

int irq_set_handler_data(unsigned int irq, void *data)
{
    struct irq_data *d = irq_get_irq_data(irq);
    if (!d) return -EINVAL;
    d->common->handler_data = data;
    return 0;
}
EXPORT_SYMBOL(irq_set_handler_data);

void irq_set_chip_and_handler_name(unsigned int irq, const struct irq_chip *chip,
                                   irq_flow_handler_t handler, const char *name)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *d = irq_desc_lookup(irq);
    if (d && !d->retiring) {
        d->irq_data.chip = chip;
        d->handle_irq = handler;
        d->name = name;
    }
    spin_unlock_irqrestore(&irq_lock, flags);
}
EXPORT_SYMBOL_GPL(irq_set_chip_and_handler_name);

int irq_chip_compose_msi_msg(struct irq_data *data, struct msi_msg *msg)
{
    for (; data; data = data->parent_data)
        if (data->chip && data->chip->irq_compose_msi_msg) {
            data->chip->irq_compose_msi_msg(data, msg);
            return 0;
        }
    return -ENOSYS;
}

static bool action_ready(struct irq_desc *d)
{
    if (!d->action || d->retiring) return false;
    if (d->depth || d->threads_oneshot) {
        d->pending = true;
        return false;
    }
    return true;
}

void handle_simple_irq(struct irq_desc *d)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    bool ready = action_ready(d);
    spin_unlock_irqrestore(&irq_lock, flags);
    if (ready) handle_irq_event(d);
}
EXPORT_SYMBOL_GPL(handle_simple_irq);

void handle_edge_irq(struct irq_desc *d)
{
    const struct irq_chip *chip = d->irq_data.chip;
    if (chip && chip->irq_ack) chip->irq_ack(&d->irq_data);
    handle_simple_irq(d);
}
EXPORT_SYMBOL(handle_edge_irq);

void handle_level_irq(struct irq_desc *d)
{
    unsigned long flags;
    const struct irq_chip *chip = d->irq_data.chip;
    spin_lock_irqsave(&irq_lock, flags);
    irq_mask_desc(d);
    if (chip && chip->irq_ack) chip->irq_ack(&d->irq_data);
    bool ready = action_ready(d);
    spin_unlock_irqrestore(&irq_lock, flags);
    if (ready) handle_irq_event(d);
    spin_lock_irqsave(&irq_lock, flags);
    if (d->action && !d->depth && !d->threads_oneshot) irq_unmask_desc(d);
    spin_unlock_irqrestore(&irq_lock, flags);
}
EXPORT_SYMBOL_GPL(handle_level_irq);

void handle_fasteoi_irq(struct irq_desc *d)
{
    handle_simple_irq(d);
    const struct irq_chip *chip = d->irq_data.chip;
    if (chip && chip->irq_eoi) chip->irq_eoi(&d->irq_data);
}
EXPORT_SYMBOL_GPL(handle_fasteoi_irq);
