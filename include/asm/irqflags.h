/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ASM_IRQFLAGS_H
#define RELIEFNT_ASM_IRQFLAGS_H
static inline unsigned long arch_local_save_flags(void)
{
    unsigned long flags;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags) :: "memory");
    return flags;
}
static inline void arch_local_irq_disable(void) { __asm__ volatile("cli" ::: "memory"); }
static inline void arch_local_irq_enable(void) { __asm__ volatile("sti" ::: "memory"); }
static inline unsigned long arch_local_irq_save(void)
{
    unsigned long flags = arch_local_save_flags();
    arch_local_irq_disable();
    return flags;
}
static inline int arch_irqs_disabled_flags(unsigned long flags) { return !(flags & (1UL << 9)); }
static inline void arch_local_irq_restore(unsigned long flags)
{
    if (arch_irqs_disabled_flags(flags)) arch_local_irq_disable();
    else arch_local_irq_enable();
}
static inline void arch_safe_halt(void) { __asm__ volatile("sti; hlt" ::: "memory"); }
#endif
