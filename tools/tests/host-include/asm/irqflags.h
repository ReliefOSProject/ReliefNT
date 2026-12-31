/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ASM_IRQFLAGS_H
#define RELIEFNT_ASM_IRQFLAGS_H

/* The test binary models the local IF bit without executing cli or sti. */
extern _Thread_local unsigned long test_irq_flags;

static inline unsigned long arch_local_save_flags(void)
{
    return test_irq_flags;
}

static inline void arch_local_irq_disable(void)
{
    test_irq_flags = 0;
}

static inline void arch_local_irq_enable(void)
{
    test_irq_flags = 1UL << 9;
}

static inline unsigned long arch_local_irq_save(void)
{
    unsigned long flags = test_irq_flags;
    arch_local_irq_disable();
    return flags;
}

static inline int arch_irqs_disabled_flags(unsigned long flags)
{
    return !(flags & (1UL << 9));
}

static inline void arch_local_irq_restore(unsigned long flags)
{
    test_irq_flags = flags;
}

#endif
