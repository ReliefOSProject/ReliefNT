/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_HARDIRQ_H
#define RELIEFNT_LINUX_HARDIRQ_H
#include <linux/preempt.h>
void irq_enter(void);
void irq_exit(void);
void irq_enter_rcu(void);
void irq_exit_rcu(void);
void synchronize_irq(unsigned int irq);
#endif
