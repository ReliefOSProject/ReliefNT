/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IRQNR_H
#define _LINUX_IRQNR_H
struct irq_desc;
extern int nr_irqs;
struct irq_desc *irq_to_desc(unsigned int irq);
unsigned int irq_get_next_irq(unsigned int offset);
#define for_each_active_irq(irq) \
    for ((irq) = irq_get_next_irq(0); (irq) < (unsigned int)nr_irqs; \
         (irq) = irq_get_next_irq((irq) + 1))
#define for_each_irq_nr(irq) for ((irq) = 0; (irq) < (unsigned int)nr_irqs; ++(irq))
#define for_each_irq_desc(irq, desc) \
    for_each_active_irq(irq) if (((desc) = irq_to_desc(irq)) != NULL)
#endif
