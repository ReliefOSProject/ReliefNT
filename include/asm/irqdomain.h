/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_IRQDOMAIN_H
#define _ASM_X86_IRQDOMAIN_H
#include <linux/irqdomain.h>
#include <asm/irq_vectors.h>
enum ioapic_domain_type {
    IOAPIC_DOMAIN_INVALID, IOAPIC_DOMAIN_LEGACY, IOAPIC_DOMAIN_STRICT, IOAPIC_DOMAIN_DYNAMIC,
};
struct ioapic_domain_cfg {
    enum ioapic_domain_type type;
    const struct irq_domain_ops *ops;
    struct device_node *dev;
};
extern const struct irq_domain_ops mp_ioapic_irqdomain_ops;
int mp_irqdomain_alloc(struct irq_domain *domain, unsigned int virq, unsigned int count, void *arg);
void mp_irqdomain_free(struct irq_domain *domain, unsigned int virq, unsigned int count);
extern struct irq_domain *x86_vector_domain;
int arch_early_irq_init(void);
#endif
