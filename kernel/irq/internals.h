/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _KERNEL_IRQ_INTERNALS_H
#define _KERNEL_IRQ_INTERNALS_H
#include <linux/irqdesc.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/export.h>
#include <linux/compiler.h>

extern spinlock_t irq_lock;
struct irq_desc *irq_desc_lookup(unsigned int irq);
void irq_mask_desc(struct irq_desc *d);
void irq_unmask_desc(struct irq_desc *d);
void handle_irq_event(struct irq_desc *desc);
void register_irq_proc(unsigned int irq, struct irq_desc *desc);
void unregister_irq_proc(unsigned int irq, struct irq_desc *desc);
void register_handler_proc(unsigned int irq, struct irqaction *action);
void unregister_handler_proc(unsigned int irq, struct irqaction *action);

#endif
