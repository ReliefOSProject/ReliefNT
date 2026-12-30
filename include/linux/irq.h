/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IRQ_H
#define _LINUX_IRQ_H
#include <linux/interrupt.h>
#include <linux/module.h>

enum {
    IRQ_TYPE_NONE = 0,
    IRQ_TYPE_EDGE_RISING = 1,
    IRQ_TYPE_EDGE_FALLING = 2,
    IRQ_TYPE_EDGE_BOTH = 3,
    IRQ_TYPE_LEVEL_HIGH = 4,
    IRQ_TYPE_LEVEL_LOW = 8,
    IRQ_TYPE_LEVEL_MASK = 12,
    IRQ_TYPE_SENSE_MASK = 15,
    IRQ_TYPE_DEFAULT = IRQ_TYPE_SENSE_MASK,
    IRQ_TYPE_PROBE = 16,
};
struct irq_chip;
struct irq_domain;
struct irq_desc;
struct msi_desc;
struct msi_msg;
typedef void (*irq_flow_handler_t)(struct irq_desc *);
enum {
    IRQD_TRIGGER_MASK = IRQ_TYPE_SENSE_MASK,
    IRQD_LEVEL = 1U << 13,
    IRQD_DEFAULT_TRIGGER_SET = 1U << 25,
    IRQD_NO_BALANCING = 1U << 10,
    IRQD_PER_CPU = 1U << 11,
    IRQD_AFFINITY_MANAGED = 1U << 21,
};
extern cpumask_var_t irq_default_affinity;
int irq_affinity_online_cpu(unsigned int cpu);
struct irq_common_data {
    unsigned int state_use_accessors;
    int node;
    void *handler_data;
    struct msi_desc *msi_desc;
    cpumask_var_t affinity;
    cpumask_var_t effective_affinity;
};
typedef unsigned long irq_hw_number_t;
struct irq_data {
    unsigned int irq;
    irq_hw_number_t hwirq;
    struct irq_common_data *common;
    const struct irq_chip *chip;
    struct irq_domain *domain;
    struct irq_data *parent_data;
    void *chip_data;
};
static inline bool irqd_affinity_is_managed(struct irq_data *d)
{
    return !!(d->common->state_use_accessors & IRQD_AFFINITY_MANAGED);
}
static inline bool irqd_can_balance(struct irq_data *d)
{
    return !(d->common->state_use_accessors & (IRQD_NO_BALANCING | IRQD_PER_CPU));
}
static inline u32 irqd_get_trigger_type(struct irq_data *d)
{
    return d->common->state_use_accessors & IRQD_TRIGGER_MASK;
}
static inline void irqd_set_trigger_type(struct irq_data *d, u32 type)
{
    d->common->state_use_accessors &= ~IRQD_TRIGGER_MASK;
    d->common->state_use_accessors |= (type & IRQD_TRIGGER_MASK) | IRQD_DEFAULT_TRIGGER_SET;
}
static inline bool irqd_is_level_type(struct irq_data *d)
{
    return !!(d->common->state_use_accessors & IRQD_LEVEL);
}
enum {
    IRQCHIP_SET_TYPE_MASKED = 1U << 0,
    IRQCHIP_MASK_ON_SUSPEND = 1U << 2,
    IRQCHIP_SKIP_SET_WAKE = 1U << 4,
    IRQCHIP_IMMUTABLE = 1U << 11,
};
struct irq_chip {
    const char *name;
    void (*irq_ack)(struct irq_data *);
    void (*irq_eoi)(struct irq_data *);
    int (*irq_set_affinity)(struct irq_data *, const struct cpumask *, bool);
    void (*irq_compose_msi_msg)(struct irq_data *, struct msi_msg *);
    void (*irq_write_msi_msg)(struct irq_data *, struct msi_msg *);
    void (*irq_mask)(struct irq_data *);
    void (*irq_unmask)(struct irq_data *);
    int (*irq_set_type)(struct irq_data *, unsigned int);
    int (*irq_request_resources)(struct irq_data *);
    void (*irq_release_resources)(struct irq_data *);
    unsigned long flags;
};
enum { IRQ_SET_MASK_OK, IRQ_SET_MASK_OK_NOCOPY, IRQ_SET_MASK_OK_DONE };
static inline struct msi_desc *irq_data_get_msi_desc(struct irq_data *d)
{
    return d->common->msi_desc;
}
static inline struct cpumask *irq_data_get_affinity_mask(struct irq_data *d)
{
    return d->common->affinity;
}
static inline const struct cpumask *irq_data_get_effective_affinity_mask(struct irq_data *d)
{
    return d->common->effective_affinity;
}
static inline void irq_data_update_effective_affinity(struct irq_data *d, const struct cpumask *mask)
{
    cpumask_copy(d->common->effective_affinity, mask);
}
static inline irq_hw_number_t irqd_to_hwirq(struct irq_data *d) { return d->hwirq; }
static inline const struct irq_chip *irq_data_get_irq_chip(struct irq_data *d) { return d->chip; }
static inline void *irq_data_get_irq_handler_data(struct irq_data *d) { return d->common->handler_data; }
static inline void *irq_data_get_irq_chip_data(struct irq_data *data)
{
    return data->chip_data;
}
int __irq_alloc_descs(int irq, unsigned int from, unsigned int count, int node,
                      struct module *owner, const struct irq_affinity_desc *affinity);
#define irq_alloc_descs(irq, from, count, node) \
    __irq_alloc_descs(irq, from, count, node, THIS_MODULE, NULL)
#define irq_alloc_desc_at(irq, node) irq_alloc_descs(irq, irq, 1, node)
#define irq_alloc_desc_from(from, node) irq_alloc_descs(-1, from, 1, node)
#define irq_alloc_desc(node) irq_alloc_desc_from(1, node)
void irq_free_descs(unsigned int from, unsigned int count);
static inline void irq_free_desc(unsigned int irq) { irq_free_descs(irq, 1); }
int irq_set_chip(unsigned int irq, const struct irq_chip *chip);
int irq_set_chip_data(unsigned int irq, void *data);
struct irq_data *irq_get_irq_data(unsigned int irq);
static inline unsigned int irq_get_trigger_type(unsigned int irq)
{
    struct irq_data *d = irq_get_irq_data(irq);
    return d ? irqd_get_trigger_type(d) : IRQ_TYPE_NONE;
}
int can_request_irq(unsigned int irq, unsigned long irqflags);
int irq_set_irq_type(unsigned int irq, unsigned int type);
extern struct irq_chip dummy_irq_chip;
int generic_handle_irq(unsigned int irq);
int generic_handle_irq_safe(unsigned int irq);
int generic_handle_domain_irq(struct irq_domain *domain, unsigned int hwirq);
int irq_set_handler_data(unsigned int irq, void *data);
int irq_set_msi_desc_off(unsigned int irq_base, unsigned int offset, struct msi_desc *entry);
int irq_set_msi_desc(unsigned int irq, struct msi_desc *entry);
static inline struct msi_desc *irq_get_msi_desc(unsigned int irq)
{
    struct irq_data *d = irq_get_irq_data(irq);
    return d ? irq_data_get_msi_desc(d) : NULL;
}
static inline void *irq_get_chip_data(unsigned int irq)
{
    struct irq_data *d = irq_get_irq_data(irq);
    return d ? d->chip_data : NULL;
}
static inline const struct irq_chip *irq_get_chip(unsigned int irq)
{
    struct irq_data *d = irq_get_irq_data(irq);
    return d ? d->chip : NULL;
}
static inline const struct cpumask *irq_get_affinity_mask(unsigned int irq)
{
    struct irq_data *d = irq_get_irq_data(irq);
    return d ? irq_data_get_affinity_mask(d) : NULL;
}
void irq_set_chip_and_handler_name(unsigned int irq, const struct irq_chip *chip,
                                   irq_flow_handler_t handler, const char *name);
static inline void irq_set_chip_and_handler(unsigned int irq, const struct irq_chip *chip,
                                            irq_flow_handler_t handler)
{
    irq_set_chip_and_handler_name(irq, chip, handler, NULL);
}
void handle_simple_irq(struct irq_desc *desc);
void handle_edge_irq(struct irq_desc *desc);
void handle_level_irq(struct irq_desc *desc);
void handle_fasteoi_irq(struct irq_desc *desc);
int irq_chip_compose_msi_msg(struct irq_data *data, struct msi_msg *msg);
#endif
