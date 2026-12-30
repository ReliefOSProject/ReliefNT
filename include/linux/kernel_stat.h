/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_KERNEL_STAT_H
#define _LINUX_KERNEL_STAT_H
#include <linux/types.h>
unsigned int kstat_softirqs_cpu(unsigned int irq, int cpu);
unsigned int kstat_irqs_cpu(unsigned int irq, int cpu);
unsigned int kstat_irqs_usr(unsigned int irq);
#endif
