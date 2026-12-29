/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_INTERRUPT_H
#define RELIEFNT_LINUX_INTERRUPT_H
#include <linux/irqreturn.h>
#include <linux/hardirq.h>
#include <linux/types.h>

#define IRQF_TRIGGER_NONE  0x00000000
#define IRQF_SHARED        0x00000080
#define IRQF_NOBALANCING   0x00000800
#define IRQF_ONESHOT       0x00002000
#define IRQF_NO_SUSPEND    0x00004000
#define IRQF_NO_THREAD     0x00010000
#define IRQF_COND_ONESHOT  0x00200000

typedef irqreturn_t (*irq_handler_t)(int, void *);
int request_threaded_irq(unsigned int irq, irq_handler_t handler, irq_handler_t thread_fn,
                         unsigned long flags, const char *name, void *dev);
static inline int request_irq(unsigned int irq, irq_handler_t handler, unsigned long flags,
                              const char *name, void *dev)
{
    return request_threaded_irq(irq, handler, NULL, flags | IRQF_COND_ONESHOT, name, dev);
}
const void *free_irq(unsigned int irq, void *dev_id);
#endif
