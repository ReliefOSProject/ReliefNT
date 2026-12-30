/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IRQ_WORK_H
#define _LINUX_IRQ_WORK_H
#include <linux/llist.h>
#include <linux/atomic.h>

enum {
    IRQ_WORK_PENDING = 1, IRQ_WORK_BUSY = 2, IRQ_WORK_LAZY = 4, IRQ_WORK_HARD_IRQ = 8,
    IRQ_WORK_CLAIMED = IRQ_WORK_PENDING | IRQ_WORK_BUSY,
};

struct __call_single_node {
    struct llist_node llist;
    union { unsigned int u_flags; atomic_t a_flags; };
};
struct irq_work {
    struct __call_single_node node;
    void (*func)(struct irq_work *);
};

#define __IRQ_WORK_INIT(fn, flags) ((struct irq_work){.node.u_flags = (flags), .func = (fn)})
#define IRQ_WORK_INIT(fn) __IRQ_WORK_INIT(fn, 0)
#define IRQ_WORK_INIT_LAZY(fn) __IRQ_WORK_INIT(fn, IRQ_WORK_LAZY)
#define IRQ_WORK_INIT_HARD(fn) __IRQ_WORK_INIT(fn, IRQ_WORK_HARD_IRQ)
#define DEFINE_IRQ_WORK(name, fn) struct irq_work name = IRQ_WORK_INIT(fn)
static inline void init_irq_work(struct irq_work *work, void (*fn)(struct irq_work *))
{
    *work = IRQ_WORK_INIT(fn);
}
static inline bool irq_work_is_pending(struct irq_work *work)
{
    return atomic_read(&work->node.a_flags) & IRQ_WORK_PENDING;
}
static inline bool irq_work_is_hard(struct irq_work *work)
{
    return atomic_read(&work->node.a_flags) & IRQ_WORK_HARD_IRQ;
}
bool irq_work_is_busy(struct irq_work *work);
bool irq_work_queue(struct irq_work *work);
bool irq_work_queue_on(struct irq_work *work, int cpu);
void irq_work_run(void);
void irq_work_tick(void);
void irq_work_sync(struct irq_work *work);
#endif
