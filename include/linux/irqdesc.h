/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IRQDESC_H
#define _LINUX_IRQDESC_H
#include <linux/irq.h>
#include <linux/wait.h>
#include <linux/mutex.h>

struct irqstat { unsigned int cnt; };
struct irq_desc {
    struct irqstat kstat_irqs[NR_CPUS];
    unsigned int tot_count, irq_count, irqs_unhandled;
    unsigned long last_unhandled;
    struct proc_dir_entry *dir;
    struct irq_common_data irq_common_data;
    struct irq_data irq_data;
    irq_flow_handler_t handle_irq;
    struct irqaction *action;
    const struct cpumask *affinity_hint;
    unsigned int depth, active;
    struct mutex request_mutex;
    const char *name;
    struct module *owner;
    wait_queue_head_t wait_for_threads;
    atomic_t threads_active;
    unsigned long threads_oneshot;
    bool draining, retiring, pending;
    struct irq_desc *next;
};

struct irq_desc *irq_to_desc(unsigned int irq);
static inline struct irq_data *irq_desc_get_irq_data(struct irq_desc *d) { return &d->irq_data; }
static inline unsigned int irq_desc_get_irq(struct irq_desc *d) { return d->irq_data.irq; }
static inline void *irq_desc_get_handler_data(struct irq_desc *d) { return d->irq_common_data.handler_data; }
static inline void *irq_desc_get_chip_data(struct irq_desc *d) { return d->irq_data.chip_data; }
static inline const struct irq_chip *irq_desc_get_chip(struct irq_desc *d) { return d->irq_data.chip; }
static inline struct irq_desc *irq_data_to_desc(struct irq_data *d)
{
    return container_of(d->common, struct irq_desc, irq_common_data);
}
/** @brief Select the flow handler while the descriptor is locked in irq_set_type. */
static inline void irq_set_handler_locked(struct irq_data *data, irq_flow_handler_t handler)
{
    irq_data_to_desc(data)->handle_irq = handler;
}
static inline unsigned int irq_desc_kstat_cpu(struct irq_desc *desc, unsigned int cpu)
{
    return cpu < NR_CPUS ? __atomic_load_n(&desc->kstat_irqs[cpu].cnt, __ATOMIC_RELAXED) : 0;
}
static inline void generic_handle_irq_desc(struct irq_desc *d)
{
    unsigned int cpu = raw_smp_processor_id();
    if (cpu < NR_CPUS) __atomic_fetch_add(&d->kstat_irqs[cpu].cnt, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&d->tot_count, 1, __ATOMIC_RELAXED);
    d->handle_irq(d);
}
#endif
