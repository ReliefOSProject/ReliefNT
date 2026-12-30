/* SPDX-License-Identifier: Apache-2.0 */
#include "internals.h"
#include <linux/msi.h>
#include <linux/string.h>

#include <linux/sprintf.h>
#include <linux/sysfs.h>

static const struct attribute_group msi_irqs_group = { .name = "msi_irqs" };

struct msi_device_data {
    unsigned long properties;
    struct mutex mutex;
    struct msi_dev_domain __domains[MSI_MAX_DEVICE_IRQDOMAINS];
    unsigned long __iter_idx;
};

static struct xarray *msi_store(struct device *dev, unsigned int domid)
{
    if (domid >= MSI_MAX_DEVICE_IRQDOMAINS || !dev->msi.data) return NULL;
    return &dev->msi.data->__domains[domid].store;
}

static void free_desc(struct msi_desc *entry)
{
    kfree(entry->affinity);
    kfree(entry);
}

static void msi_device_data_release(void *data)
{
    struct device *dev = data;
    struct msi_device_data *md = dev->msi.data;
    for (unsigned int i = 0; i < MSI_MAX_DEVICE_IRQDOMAINS; ++i) {
        if (md->__domains[i].domain) {
            msi_domain_free_irqs_all(dev, i);
            msi_remove_device_irq_domain(dev, i);
        }
        struct xarray *xa = &md->__domains[i].store;
        unsigned long index;
        struct msi_desc *desc;
        xa_for_each(xa, index, desc) free_desc(desc);
        xa_destroy(xa);
    }
    if (dev->kobj.sd) sysfs_remove_group(&dev->kobj, &msi_irqs_group);
    mutex_destroy(&md->mutex);
    dev->msi.data = NULL;
    kfree(md);
}

int msi_setup_device_data(struct device *dev)
{
    if (dev->msi.data) return 0;
    struct msi_device_data *md = kzalloc(sizeof(*md), GFP_KERNEL);
    if (!md) return -ENOMEM;
    mutex_init(&md->mutex);
    for (unsigned int i = 0; i < MSI_MAX_DEVICE_IRQDOMAINS; ++i) xa_init(&md->__domains[i].store);
    if (dev->kobj.sd) {
        int rc = sysfs_create_group(&dev->kobj, &msi_irqs_group);
        if (rc) {
            mutex_destroy(&md->mutex);
            kfree(md);
            return rc;
        }
    }
    dev->msi.data = md;
    return devm_add_action_or_reset(dev, msi_device_data_release, dev);
}

void msi_lock_descs(struct device *dev) { mutex_lock(&dev->msi.data->mutex); }
EXPORT_SYMBOL_GPL(msi_lock_descs);
void msi_unlock_descs(struct device *dev)
{
    dev->msi.data->__iter_idx = MSI_MAX_INDEX + 1;
    mutex_unlock(&dev->msi.data->mutex);
}
EXPORT_SYMBOL_GPL(msi_unlock_descs);

static struct msi_desc *find_desc(struct device *dev, unsigned int domid, unsigned long index,
                                  enum msi_desc_filter filter)
{
    struct xarray *xa = msi_store(dev, domid);
    if (!xa) return NULL;
    struct msi_desc *entry;
    while ((entry = xa_find(xa, &index, MSI_MAX_INDEX, XA_PRESENT))) {
        if (filter == MSI_DESC_ALL || !!entry->irq == (filter == MSI_DESC_ASSOCIATED)) break;
        ++index;
    }
    dev->msi.data->__iter_idx = entry ? index : MSI_MAX_INDEX + 1;
    return entry;
}

struct msi_desc *msi_domain_first_desc(struct device *dev, unsigned int domid, enum msi_desc_filter filter)
{
    return find_desc(dev, domid, 0, filter);
}
EXPORT_SYMBOL_GPL(msi_domain_first_desc);

struct msi_desc *msi_next_desc(struct device *dev, unsigned int domid, enum msi_desc_filter filter)
{
    if (!dev->msi.data) return NULL;
    return find_desc(dev, domid, dev->msi.data->__iter_idx + 1, filter);
}
EXPORT_SYMBOL_GPL(msi_next_desc);

int msi_domain_insert_msi_desc(struct device *dev, unsigned int domid, struct msi_desc *init)
{
    struct xarray *xa = msi_store(dev, domid);
    if (!xa || !init->nvec_used || init->nvec_used > MSI_MAX_INDEX + 1) return -EINVAL;
    struct msi_desc *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry) return -ENOMEM;
    *entry = *init;
    entry->dev = dev;
    if (init->affinity) {
        size_t bytes = init->nvec_used * sizeof(*init->affinity);
        entry->affinity = kmalloc(bytes, GFP_KERNEL);
        if (!entry->affinity) { kfree(entry); return -ENOMEM; }
        memcpy(entry->affinity, init->affinity, bytes);
    }
    int rc = xa_insert(xa, entry->msi_index, entry, GFP_KERNEL);
    if (rc) free_desc(entry);
    return rc;
}

void msi_domain_free_msi_descs_range(struct device *dev, unsigned int domid,
                                     unsigned int first, unsigned int last)
{
    struct xarray *xa = msi_store(dev, domid);
    if (!xa) return;
    unsigned long index;
    struct msi_desc *entry;
    xa_for_each_range(xa, index, entry, first, last) {
        if (entry->irq) continue;
        xa_erase(xa, index);
        free_desc(entry);
    }
}

unsigned int msi_domain_get_virq(struct device *dev, unsigned int domid, unsigned int index)
{
    struct xarray *xa = msi_store(dev, domid);
    if (!xa) return 0;
    msi_lock_descs(dev);
    struct msi_desc *entry = xa_load(xa, index);
    unsigned int irq = entry ? entry->irq : 0;
    if (!entry && index) {
        entry = xa_load(xa, 0);
        if (entry && entry->irq && index < entry->nvec_used) irq = entry->irq + index;
    }
    msi_unlock_descs(dev);
    return irq;
}
EXPORT_SYMBOL_GPL(msi_domain_get_virq);

int irq_set_msi_desc_off(unsigned int base, unsigned int offset, struct msi_desc *entry)
{
    struct irq_data *data = irq_get_irq_data(base + offset);
    if (!data) return -EINVAL;
    data->common->msi_desc = entry;
    if (entry && !offset) entry->irq = base;
    return 0;
}

int irq_set_msi_desc(unsigned int irq, struct msi_desc *entry)
{
    return irq_set_msi_desc_off(irq, 0, entry);
}

void get_cached_msi_msg(unsigned int irq, struct msi_msg *msg)
{
    struct msi_desc *entry = irq_get_msi_desc(irq);
    if (entry) *msg = entry->msg;
    else *msg = (struct msi_msg){0};
}
EXPORT_SYMBOL_GPL(get_cached_msi_msg);

static ssize_t msi_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    bool msix = msi_match_device_irq_domain(dev, MSI_DEFAULT_DOMAIN, DOMAIN_BUS_PCI_DEVICE_MSIX);
    return sysfs_emit(buf, "%s\n", msix ? "msix" : "msi");
}

static void msi_sysfs_remove_desc(struct msi_desc *desc)
{
    if (!desc->sysfs_attrs) return;
    for (unsigned int i = 0; i < desc->nvec_used; ++i) {
        struct attribute *attr = &desc->sysfs_attrs[i].attr;
        if (!attr->name) break;
        sysfs_remove_file_from_group(&desc->dev->kobj, attr, msi_irqs_group.name);
        kfree(attr->name);
    }
    kfree(desc->sysfs_attrs);
    desc->sysfs_attrs = NULL;
}

static int msi_sysfs_populate_desc(struct msi_desc *desc)
{
    if (!desc->dev->kobj.sd) return 0;
    desc->sysfs_attrs = kcalloc(desc->nvec_used, sizeof(*desc->sysfs_attrs), GFP_KERNEL);
    if (!desc->sysfs_attrs) return -ENOMEM;
    for (unsigned int i = 0; i < desc->nvec_used; ++i) {
        struct device_attribute *attr = &desc->sysfs_attrs[i];
        attr->show = msi_mode_show;
        attr->attr.mode = 0444;
        attr->attr.name = kasprintf(GFP_KERNEL, "%u", desc->irq + i);
        if (!attr->attr.name) return -ENOMEM;
        int rc = sysfs_add_file_to_group(&desc->dev->kobj, &attr->attr, msi_irqs_group.name);
        if (rc) {
            kfree(attr->attr.name);
            attr->attr.name = NULL;
            return rc;
        }
    }
    return 0;
}

static void msi_domain_free(struct irq_domain *domain, unsigned int base, unsigned int count)
{
    struct msi_domain_info *info = msi_get_domain_info(domain);
    if (info->ops->msi_free)
        for (unsigned int i = 0; i < count; ++i) info->ops->msi_free(domain, info, base + i);
    irq_domain_free_irqs_parent(domain, base, count);
}

static int msi_domain_alloc(struct irq_domain *domain, unsigned int base,
                            unsigned int count, void *arg)
{
    struct msi_domain_info *info = msi_get_domain_info(domain);
    struct msi_domain_ops *ops = info->ops;
    msi_alloc_info_t *alloc = arg;
    irq_hw_number_t hw = ops->get_hwirq ? ops->get_hwirq(info, alloc) : alloc->hwirq;
    if (hw >= info->hwsize || count > info->hwsize - hw) return -ENOSPC;
    int rc = irq_domain_alloc_irqs_parent(domain, base, count, arg);
    if (rc) return rc;
    for (unsigned int i = 0; i < count; ++i) {
        if (ops->msi_init) {
            rc = ops->msi_init(domain, info, base + i, hw + i, alloc);
            if (rc) {
                if (ops->msi_free)
                    while (i) ops->msi_free(domain, info, base + --i);
                irq_domain_free_irqs_parent(domain, base, count);
                return rc;
            }
        } else {
            irq_domain_set_info(domain, base + i, hw + i, info->chip, info->chip_data,
                                info->handler, info->handler_data, info->handler_name);
        }
    }
    return 0;
}

static int msi_domain_activate(struct irq_domain *domain, struct irq_data *data, bool reserve)
{
    (void)domain;
    (void)reserve;
    struct msi_msg msg = {0};
    int rc = irq_chip_compose_msi_msg(data, &msg);
    if (rc) return rc;
    if (!data->chip || !data->chip->irq_write_msi_msg) return -EOPNOTSUPP;
    data->chip->irq_write_msi_msg(data, &msg);
    return 0;
}

static void msi_domain_deactivate(struct irq_domain *domain, struct irq_data *data)
{
    (void)domain;
    struct msi_msg msg = {0};
    if (data->chip && data->chip->irq_write_msi_msg)
        data->chip->irq_write_msi_msg(data, &msg);
}

static const struct irq_domain_ops msi_irq_domain_ops = {
    .alloc = msi_domain_alloc, .free = msi_domain_free,
    .activate = msi_domain_activate, .deactivate = msi_domain_deactivate,
};

struct irq_domain *msi_get_device_domain(struct device *dev, unsigned int domid)
{
    return msi_store(dev, domid) ? dev->msi.data->__domains[domid].domain : NULL;
}

bool msi_match_device_irq_domain(struct device *dev, unsigned int domid, enum irq_domain_bus_token token)
{
    struct irq_domain *domain = msi_get_device_domain(dev, domid);
    return domain && domain->bus_token == token;
}

/** @brief Clone the chip and operations for one device, retaining the parent
 * vector domain for interrupt routing and allocation. */
bool msi_create_device_irq_domain(struct device *dev, unsigned int domid,
                                  const struct msi_domain_template *template,
                                  unsigned int hwsize, void *domain_data, void *chip_data)
{
    struct irq_domain *parent = dev_get_msi_domain(dev);
    if (!parent || !template || !msi_store(dev, domid) || hwsize > MSI_MAX_INDEX + 1) return false;
    struct msi_domain_template *t = kmalloc(sizeof(*t), GFP_KERNEL);
    if (!t) return false;
    *t = *template;
    t->info.ops = &t->ops;
    t->info.chip = &t->chip;
    t->info.chip_data = chip_data;
    t->info.data = domain_data;
    t->info.hwsize = hwsize ? hwsize : MSI_MAX_INDEX + 1;
    if (!t->chip.name) t->chip.name = t->name;
    msi_lock_descs(dev);
    struct msi_dev_domain *dd = &dev->msi.data->__domains[domid];
    if (dd->domain) goto fail;
    struct irq_domain *domain = irq_domain_create_hierarchy(parent,
            IRQ_DOMAIN_FLAG_MSI | IRQ_DOMAIN_FLAG_MSI_DEVICE, hwsize, NULL,
            &msi_irq_domain_ops, &t->info);
    if (!domain) goto fail;
    domain->bus_token = t->info.bus_token;
    domain->name = t->chip.name;
    dd->domain = domain;
    msi_unlock_descs(dev);
    return true;
fail:
    msi_unlock_descs(dev);
    kfree(t);
    return false;
}

void msi_remove_device_irq_domain(struct device *dev, unsigned int domid)
{
    if (!msi_store(dev, domid)) return;
    msi_lock_descs(dev);
    struct msi_dev_domain *dd = &dev->msi.data->__domains[domid];
    if (dd->domain && !dd->domain->mapcount) {
        struct msi_domain_info *info = msi_get_domain_info(dd->domain);
        irq_domain_remove(dd->domain);
        dd->domain = NULL;
        kfree(container_of(info, struct msi_domain_template, info));
    }
    msi_unlock_descs(dev);
}

static void msi_free_desc_irqs(struct msi_desc *entry)
{
    if (!entry->irq) return;
    for (unsigned int i = 0; i < entry->nvec_used; ++i) {
        struct irq_desc *d = irq_to_desc(entry->irq + i);
        if (d && d->action) return;
    }
    msi_sysfs_remove_desc(entry);
    for (unsigned int i = 0; i < entry->nvec_used; ++i)
        irq_domain_deactivate_irq(irq_get_irq_data(entry->irq + i));
    irq_domain_free_irqs(entry->irq, entry->nvec_used);
    entry->irq = 0;
}

static int msi_alloc_desc_irqs(struct irq_domain *domain, struct msi_desc *entry,
                               msi_alloc_info_t *arg)
{
    struct msi_domain_info *info = msi_get_domain_info(domain);
    arg->desc = entry;
    arg->hwirq = entry->msi_index;
    if (info->ops->prepare_desc) info->ops->prepare_desc(domain, arg, entry);
    if (info->ops->set_desc) info->ops->set_desc(arg, entry);
    int base = __irq_domain_alloc_irqs(domain, -1, entry->nvec_used, -1, arg, false, entry->affinity);
    if (base < 0) return base;
    for (unsigned int i = 0; i < entry->nvec_used; ++i) {
        irq_set_msi_desc_off(base, i, entry);
        struct irq_desc *desc = irq_to_desc(base + i);
        if (entry->dev->driver) desc->owner = entry->dev->driver->owner;
        if (info->flags & MSI_FLAG_ACTIVATE_EARLY) {
            int rc = irq_domain_activate_irq(&desc->irq_data, false);
            if (rc) return rc;
        }
    }
    return (info->flags & MSI_FLAG_DEV_SYSFS) ? msi_sysfs_populate_desc(entry) : 0;
}

int msi_domain_alloc_irqs_range_locked(struct device *dev, unsigned int domid,
                                        unsigned int first, unsigned int last)
{
    struct irq_domain *domain = msi_get_device_domain(dev, domid);
    if (!domain || first > last || last > MSI_MAX_INDEX) return -EINVAL;
    struct msi_domain_info *info = msi_get_domain_info(domain);
    if (last >= info->hwsize) return -ERANGE;
    struct xarray *xa = msi_store(dev, domid);
    unsigned long index;
    struct msi_desc *entry;
    msi_alloc_info_t arg = {0};
    unsigned int nvec = 0;
    xa_for_each_range(xa, index, entry, first, last) {
        if (entry->irq) return -EBUSY;
        nvec += entry->nvec_used;
    }
    if (!nvec) return -EINVAL;
    if (info->ops->msi_prepare) {
        int rc = info->ops->msi_prepare(domain, dev, nvec, &arg);
        if (rc) return rc;
    }
    xa_for_each_range(xa, index, entry, first, last) {
        int rc = msi_alloc_desc_irqs(domain, entry, &arg);
        if (rc) {
            msi_domain_free_irqs_range_locked(dev, domid, first, index);
            return rc;
        }
    }
    return 0;
}

int msi_domain_alloc_irqs_all_locked(struct device *dev, unsigned int domid, int nirqs)
{
    struct irq_domain *domain = msi_get_device_domain(dev, domid);
    if (!domain || nirqs < 1) return -EINVAL;
    return msi_domain_alloc_irqs_range_locked(dev, domid, 0, msi_get_domain_info(domain)->hwsize - 1);
}

int msi_domain_alloc_irqs_range(struct device *dev, unsigned int domid,
                                unsigned int first, unsigned int last)
{
    if (!msi_store(dev, domid)) return -EINVAL;
    msi_lock_descs(dev);
    int rc = msi_domain_alloc_irqs_range_locked(dev, domid, first, last);
    msi_unlock_descs(dev);
    return rc;
}

void msi_domain_free_irqs_range_locked(struct device *dev, unsigned int domid,
                                        unsigned int first, unsigned int last)
{
    struct irq_domain *domain = msi_get_device_domain(dev, domid);
    if (!domain) return;
    struct msi_domain_info *info = msi_get_domain_info(domain);
    unsigned long index;
    struct msi_desc *entry;
    struct xarray *xa = msi_store(dev, domid);
    xa_for_each_range(xa, index, entry, first, last) msi_free_desc_irqs(entry);
    if (info->flags & MSI_FLAG_FREE_MSI_DESCS)
        msi_domain_free_msi_descs_range(dev, domid, first, last);
    if (info->ops->msi_post_free) info->ops->msi_post_free(domain, dev);
}

void msi_domain_free_irqs_all_locked(struct device *dev, unsigned int domid)
{
    msi_domain_free_irqs_range_locked(dev, domid, 0, MSI_MAX_INDEX);
}

void msi_domain_free_irqs_range(struct device *dev, unsigned int domid,
                                unsigned int first, unsigned int last)
{
    if (!msi_store(dev, domid)) return;
    msi_lock_descs(dev);
    msi_domain_free_irqs_range_locked(dev, domid, first, last);
    msi_unlock_descs(dev);
}

void msi_domain_free_irqs_all(struct device *dev, unsigned int domid)
{
    msi_domain_free_irqs_range(dev, domid, 0, MSI_MAX_INDEX);
}
