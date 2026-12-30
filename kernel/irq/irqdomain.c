/* SPDX-License-Identifier: Apache-2.0 */
#include "internals.h"
#include <linux/irqdomain.h>

static LIST_HEAD(irq_domain_list);
static DEFINE_MUTEX(irq_domain_mutex);

struct irq_domain *__irq_domain_add(struct fwnode_handle *fwnode, unsigned int size,
                                    irq_hw_number_t max, int direct_max,
                                    const struct irq_domain_ops *ops, void *host_data)
{
    (void)direct_max;
    if (!ops || size > max) return NULL;
    struct irq_domain *domain = kzalloc(sizeof(*domain) + size * sizeof(struct irq_data *), GFP_KERNEL);
    if (!domain) return NULL;
    domain->root = domain;
    domain->ops = ops;
    domain->host_data = host_data;
    domain->revmap_size = size;
    domain->hwirq_max = max;
    domain->fwnode = fwnode;
    if (ops->alloc) domain->flags |= IRQ_DOMAIN_FLAG_HIERARCHY;
    mutex_init(&domain->mutex);
    xa_init(&domain->revmap_tree);
    mutex_lock(&irq_domain_mutex);
    list_add(&domain->link, &irq_domain_list);
    mutex_unlock(&irq_domain_mutex);
    return domain;
}
EXPORT_SYMBOL_GPL(__irq_domain_add);

struct irq_domain *irq_domain_create_hierarchy(struct irq_domain *parent,
        unsigned int flags, unsigned int size, struct fwnode_handle *fwnode,
        const struct irq_domain_ops *ops, void *host_data)
{
    struct irq_domain *domain = __irq_domain_add(fwnode, size, size ? size : ~0UL, 0, ops, host_data);
    if (!domain) return NULL;
    domain->flags |= flags | IRQ_DOMAIN_FLAG_HIERARCHY;
    domain->parent = parent;
    if (parent) domain->root = parent->root;
    return domain;
}
EXPORT_SYMBOL_GPL(irq_domain_create_hierarchy);

void irq_domain_remove(struct irq_domain *domain)
{
    if (!domain || domain->mapcount) return;
    mutex_lock(&irq_domain_mutex);
    list_del(&domain->link);
    mutex_unlock(&irq_domain_mutex);
    xa_destroy(&domain->revmap_tree);
    mutex_destroy(&domain->mutex);
    kfree(domain);
}
EXPORT_SYMBOL_GPL(irq_domain_remove);

struct irq_desc *__irq_resolve_mapping(struct irq_domain *domain, irq_hw_number_t hwirq,
                                        unsigned int *irq)
{
    if (!domain || hwirq >= domain->hwirq_max) return NULL;
    struct irq_data *d = hwirq < domain->revmap_size ? READ_ONCE(domain->revmap[hwirq]) :
                                                       xa_load(&domain->revmap_tree, hwirq);
    if (!d) return NULL;
    if (irq) *irq = d->irq;
    return irq_data_to_desc(d);
}
EXPORT_SYMBOL_GPL(__irq_resolve_mapping);

static int publish(struct irq_data *d)
{
    struct irq_domain *domain = d->domain;
    if (d->hwirq >= domain->hwirq_max) return -EINVAL;
    if (d->hwirq < domain->revmap_size) {
        if (domain->revmap[d->hwirq]) return -EBUSY;
        WRITE_ONCE(domain->revmap[d->hwirq], d);
    } else {
        int rc = xa_insert(&domain->revmap_tree, d->hwirq, d, GFP_KERNEL);
        if (rc) return rc;
    }
    ++domain->mapcount;
    return 0;
}

static void unpublish(struct irq_data *d)
{
    struct irq_domain *domain = d->domain;
    if (d->hwirq < domain->revmap_size) {
        if (domain->revmap[d->hwirq] != d) return;
        WRITE_ONCE(domain->revmap[d->hwirq], NULL);
    } else {
        if (xa_load(&domain->revmap_tree, d->hwirq) != d) return;
        xa_erase(&domain->revmap_tree, d->hwirq);
    }
    --domain->mapcount;
}

int irq_domain_associate(struct irq_domain *domain, unsigned int irq, irq_hw_number_t hwirq)
{
    struct irq_data *d = irq_get_irq_data(irq);
    if (!domain || !d || hwirq >= domain->hwirq_max) return -EINVAL;
    mutex_lock(&domain->root->mutex);
    int rc = -EBUSY;
    if (d->domain || irq_resolve_mapping(domain, hwirq)) goto out;
    d->domain = domain;
    d->hwirq = hwirq;
    rc = domain->ops->map ? domain->ops->map(domain, irq, hwirq) : 0;
    if (!rc) {
        rc = publish(d);
        if (rc && domain->ops->unmap) domain->ops->unmap(domain, irq);
    }
    if (rc) d->domain = NULL;
out:
    mutex_unlock(&domain->root->mutex);
    return rc;
}
EXPORT_SYMBOL_GPL(irq_domain_associate);

unsigned int irq_create_mapping_affinity(struct irq_domain *domain, irq_hw_number_t hwirq,
                                          const struct irq_affinity_desc *affinity)
{
    if (!domain) return 0;
    unsigned int mapped = irq_find_mapping(domain, hwirq);
    if (mapped) return mapped;
    int irq = __irq_alloc_descs(-1, 1, 1, -1, NULL, affinity);
    if (irq < 0) return 0;
    if (!irq_domain_associate(domain, irq, hwirq)) return irq;
    irq_free_desc(irq);
    return irq_find_mapping(domain, hwirq);
}
EXPORT_SYMBOL_GPL(irq_create_mapping_affinity);

struct irq_data *irq_domain_get_irq_data(struct irq_domain *domain, unsigned int irq)
{
    struct irq_data *d = irq_get_irq_data(irq);
    while (d && d->domain != domain) d = d->parent_data;
    return d;
}
EXPORT_SYMBOL_GPL(irq_domain_get_irq_data);

void irq_domain_reset_irq_data(struct irq_data *d)
{
    d->hwirq = 0;
    d->chip = NULL;
    d->chip_data = NULL;
}
EXPORT_SYMBOL_GPL(irq_domain_reset_irq_data);

int irq_domain_set_hwirq_and_chip(struct irq_domain *domain, unsigned int irq,
                                  irq_hw_number_t hwirq, const struct irq_chip *chip, void *chip_data)
{
    struct irq_data *d = irq_domain_get_irq_data(domain, irq);
    if (!d || hwirq >= domain->hwirq_max) return -EINVAL;
    d->hwirq = hwirq;
    d->chip = chip;
    d->chip_data = chip_data;
    return 0;
}
EXPORT_SYMBOL_GPL(irq_domain_set_hwirq_and_chip);

void irq_domain_set_info(struct irq_domain *domain, unsigned int irq, irq_hw_number_t hwirq,
                          const struct irq_chip *chip, void *chip_data, irq_flow_handler_t handler,
                          void *handler_data, const char *handler_name)
{
    if (irq_domain_set_hwirq_and_chip(domain, irq, hwirq, chip, chip_data)) return;
    struct irq_desc *desc = irq_to_desc(irq);
    desc->irq_common_data.handler_data = handler_data;
    if (handler) desc->handle_irq = handler;
    desc->name = handler_name;
}
EXPORT_SYMBOL(irq_domain_set_info);

int irq_domain_alloc_irqs_parent(struct irq_domain *domain, unsigned int base,
                                 unsigned int count, void *arg)
{
    struct irq_domain *parent = domain->parent;
    if (!parent || !parent->ops->alloc) return -ENOSYS;
    return parent->ops->alloc(parent, base, count, arg);
}
EXPORT_SYMBOL_GPL(irq_domain_alloc_irqs_parent);

void irq_domain_free_irqs_parent(struct irq_domain *domain, unsigned int base, unsigned int count)
{
    struct irq_domain *parent = domain->parent;
    if (parent && parent->ops->free) parent->ops->free(parent, base, count);
}
EXPORT_SYMBOL_GPL(irq_domain_free_irqs_parent);

static void free_data(struct irq_data *d)
{
    while (d->parent_data) {
        struct irq_data *p = d->parent_data;
        d->parent_data = p->parent_data;
        kfree(p);
    }
    d->domain = NULL;
    irq_domain_reset_irq_data(d);
}

static int init_data(struct irq_domain *domain, struct irq_data *d)
{
    if (!d || d->domain) return -EBUSY;
    d->domain = domain;
    for (domain = domain->parent; domain; domain = domain->parent) {
        struct irq_data *p = kzalloc(sizeof(*p), GFP_KERNEL);
        if (!p) return -ENOMEM;
        p->irq = d->irq;
        p->domain = domain;
        p->common = d->common;
        d->parent_data = p;
        d = p;
    }
    return 0;
}

/** @brief Construct parent descriptors before allocating hardware. Only a fully
 * allocated chain is published to the interrupt-side reverse maps. */
int __irq_domain_alloc_irqs(struct irq_domain *domain, int irq_base, unsigned int count,
                            int node, void *arg, bool reuse, const struct irq_affinity_desc *affinity)
{
    if (!domain || !domain->ops->alloc || !count) return -EINVAL;
    int base = reuse ? irq_base :
        __irq_alloc_descs(irq_base, irq_base < 0 ? 1 : (unsigned int)irq_base, count, node, NULL, affinity);
    if (base < 0) return base;
    unsigned int done = 0;
    int rc;
    mutex_lock(&domain->root->mutex);
    for (; done < count; ++done) {
        struct irq_data *d = irq_get_irq_data(base + done);
        rc = init_data(domain, d);
        if (rc) {
            if (rc == -ENOMEM) free_data(d);
            goto rollback;
        }
    }
    rc = domain->ops->alloc(domain, base, count, arg);
    if (rc) goto rollback;
    for (unsigned int i = 0; i < count; ++i) {
        for (struct irq_data *d = irq_get_irq_data(base + i); d; d = d->parent_data) {
            rc = publish(d);
            if (rc) goto release;
        }
    }
    mutex_unlock(&domain->root->mutex);
    return base;
release:
    for (unsigned int i = 0; i < count; ++i)
        for (struct irq_data *d = irq_get_irq_data(base + i); d; d = d->parent_data)
            unpublish(d);
    if (domain->ops->free) domain->ops->free(domain, base, count);
rollback:
    while (done) free_data(irq_get_irq_data(base + --done));
    mutex_unlock(&domain->root->mutex);
    if (!reuse) irq_free_descs(base, count);
    return rc;
}
EXPORT_SYMBOL_GPL(__irq_domain_alloc_irqs);

int irq_domain_activate_irq(struct irq_data *data, bool reserve)
{
    if (!data || !data->domain) return 0;
    int rc = irq_domain_activate_irq(data->parent_data, reserve);
    if (!rc && data->domain->ops->activate) {
        rc = data->domain->ops->activate(data->domain, data, reserve);
        if (rc) irq_domain_deactivate_irq(data->parent_data);
    }
    return rc;
}

void irq_domain_deactivate_irq(struct irq_data *data)
{
    if (!data || !data->domain) return;
    if (data->domain->ops->deactivate) data->domain->ops->deactivate(data->domain, data);
    irq_domain_deactivate_irq(data->parent_data);
}

void irq_domain_free_irqs(unsigned int base, unsigned int count)
{
    struct irq_data *first = irq_get_irq_data(base);
    if (!first || !first->domain) return;
    struct irq_domain *domain = first->domain;
    mutex_lock(&domain->root->mutex);
    for (unsigned int i = 0; i < count; ++i) {
        struct irq_desc *desc = irq_to_desc(base + i);
        if (!desc || desc->action || desc->irq_data.domain != domain) goto out;
    }
    for (unsigned int i = 0; i < count; ++i) {
        struct irq_data *d = irq_get_irq_data(base + i);
        unregister_irq_proc(base + i, irq_data_to_desc(d));
        unsigned long flags;
        spin_lock_irqsave(&irq_lock, flags);
        for (struct irq_data *p = d; p; p = p->parent_data) unpublish(p);
        spin_unlock_irqrestore(&irq_lock, flags);
        synchronize_irq(base + i);
    }
    if (domain->ops->free) domain->ops->free(domain, base, count);
    for (unsigned int i = 0; i < count; ++i) free_data(irq_get_irq_data(base + i));
    irq_free_descs(base, count);
out:
    mutex_unlock(&domain->root->mutex);
}

void irq_dispose_mapping(unsigned int irq)
{
    struct irq_data *d = irq_get_irq_data(irq);
    if (!d || !d->domain || irq_data_to_desc(d)->action) return;
    struct irq_domain *domain = d->domain;
    if (irq_domain_is_hierarchy(domain)) {
        irq_domain_free_irqs(irq, 1);
        return;
    }
    mutex_lock(&domain->root->mutex);
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    unpublish(d);
    spin_unlock_irqrestore(&irq_lock, flags);
    synchronize_irq(irq);
    if (domain->ops->unmap) domain->ops->unmap(domain, irq);
    irq_free_desc(irq);
    mutex_unlock(&domain->root->mutex);
}
EXPORT_SYMBOL_GPL(irq_dispose_mapping);

int generic_handle_domain_irq(struct irq_domain *domain, unsigned int hwirq)
{
    unsigned long flags;
    spin_lock_irqsave(&irq_lock, flags);
    struct irq_desc *desc = irq_resolve_mapping(domain, hwirq);
    if (!desc || !desc->handle_irq || desc->retiring) {
        spin_unlock_irqrestore(&irq_lock, flags);
        return -EINVAL;
    }
    ++desc->active;
    spin_unlock_irqrestore(&irq_lock, flags);
    generic_handle_irq_desc(desc);
    spin_lock_irqsave(&irq_lock, flags);
    --desc->active;
    spin_unlock_irqrestore(&irq_lock, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(generic_handle_domain_irq);
