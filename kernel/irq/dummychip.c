/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/irq.h>

static void noop(struct irq_data *data) { (void)data; }

struct irq_chip dummy_irq_chip = {
    .name = "dummy", .irq_mask = noop, .irq_unmask = noop, .irq_ack = noop,
};
EXPORT_SYMBOL_GPL(dummy_irq_chip);
