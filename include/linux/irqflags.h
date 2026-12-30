/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_IRQFLAGS_H
#define RELIEFNT_LINUX_IRQFLAGS_H
#include <asm/irqflags.h>
#define local_irq_enable() arch_local_irq_enable()
#define local_irq_disable() arch_local_irq_disable()
#define local_irq_save(flags) do { (flags) = arch_local_irq_save(); } while (0)
#define local_irq_restore(flags) arch_local_irq_restore(flags)
#define local_save_flags(flags) do { (flags) = arch_local_save_flags(); } while (0)
#define irqs_disabled_flags(flags) arch_irqs_disabled_flags(flags)
#define irqs_disabled() irqs_disabled_flags(arch_local_save_flags())
#define safe_halt() arch_safe_halt()
#endif
