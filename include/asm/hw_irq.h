/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_HW_IRQ_H
#define _ASM_X86_HW_IRQ_H
#include <linux/irq.h>

enum irq_alloc_type {
    X86_IRQ_ALLOC_TYPE_IOAPIC = 1, X86_IRQ_ALLOC_TYPE_HPET,
    X86_IRQ_ALLOC_TYPE_PCI_MSI, X86_IRQ_ALLOC_TYPE_PCI_MSIX,
    X86_IRQ_ALLOC_TYPE_DMAR, X86_IRQ_ALLOC_TYPE_AMDVI, X86_IRQ_ALLOC_TYPE_UV,
};
struct ioapic_alloc_info {
    int pin, node;
    u32 is_level:1, active_low:1, valid:1;
};
struct irq_alloc_info {
    enum irq_alloc_type type;
    u32 flags, devid;
    irq_hw_number_t hwirq;
    const struct cpumask *mask;
    struct msi_desc *desc;
    void *data;
    union { struct ioapic_alloc_info ioapic; };
};
#endif
