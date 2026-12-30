/* SPDX-License-Identifier: Apache-2.0 */
#include "msi.h"

static int update_control(struct pci_dev *dev, int pos, u16 clear, u16 set)
{
    u16 ctrl;
    if (pci_read_config_word(dev, pos, &ctrl) || ctrl == UINT16_MAX) return -EIO;
    ctrl = (ctrl & ~clear) | set;
    if (pci_write_config_word(dev, pos, ctrl)) return -EIO;
    u16 readback;
    if (pci_read_config_word(dev, pos, &readback) || ((ctrl ^ readback) & (clear | set)))
        return -EIO;
    return 0;
}

/** @brief Discover capabilities and quiesce messages left enabled by firmware. */
void pci_msi_init(struct pci_dev *dev)
{
    u16 ctrl;
    int pos = pci_find_capability(dev, PCI_CAP_ID_MSI);
    if (pos && !pci_read_config_word(dev, pos + PCI_MSI_FLAGS, &ctrl)) {
        unsigned int size = (ctrl & PCI_MSI_FLAGS_MASKBIT) ? 20 : 10;
        if (ctrl & PCI_MSI_FLAGS_64BIT) size += 4;
        if (pos + size <= PCI_CFG_SPACE_SIZE && (ctrl & PCI_MSI_FLAGS_QMASK) <= (5 << 1)) {
            dev->msi_cap = pos;
            if (ctrl & PCI_MSI_FLAGS_ENABLE)
                update_control(dev, pos + PCI_MSI_FLAGS, PCI_MSI_FLAGS_ENABLE, 0);
        }
    }
    pos = pci_find_capability(dev, PCI_CAP_ID_MSIX);
    if (pos && pos <= PCI_CFG_SPACE_SIZE - 12 &&
        !pci_read_config_word(dev, pos + PCI_MSIX_FLAGS, &ctrl) && ctrl != UINT16_MAX) {
        dev->msix_cap = pos;
        if (ctrl & PCI_MSIX_FLAGS_ENABLE)
            update_control(dev, pos + PCI_MSIX_FLAGS, PCI_MSIX_FLAGS_ENABLE, 0);
    }
}

static void __iomem *msix_entry_addr(struct msi_desc *desc)
{
    return desc->pci.mask_base + (unsigned long)desc->msi_index * PCI_MSIX_ENTRY_SIZE;
}

static void msix_write_vector_ctrl(struct msi_desc *desc, u32 ctrl)
{
    void __iomem *addr = msix_entry_addr(desc) + PCI_MSIX_ENTRY_VECTOR_CTRL;
    writel(ctrl, addr);
    readl(addr);
}

static void pci_msi_update_mask(struct irq_data *data, bool mask)
{
    struct msi_desc *desc = irq_data_get_msi_desc(data);
    if (!desc || !desc->pci.msi_attrib.can_mask) return;
    struct pci_dev *dev = to_pci_dev(desc->dev);
    unsigned long flags;
    raw_spin_lock_irqsave(&dev->msi_lock, flags);
    if (desc->pci.msi_attrib.is_msix) {
        if (mask) desc->pci.msix_ctrl |= PCI_MSIX_ENTRY_CTRL_MASKBIT;
        else desc->pci.msix_ctrl &= ~PCI_MSIX_ENTRY_CTRL_MASKBIT;
        msix_write_vector_ctrl(desc, desc->pci.msix_ctrl);
    } else {
        u32 bit = 1U << (data->irq - desc->irq);
        if (mask) desc->pci.msi_mask |= bit;
        else desc->pci.msi_mask &= ~bit;
        pci_write_config_dword(dev, desc->pci.mask_pos, desc->pci.msi_mask);
    }
    raw_spin_unlock_irqrestore(&dev->msi_lock, flags);
}

void pci_msi_mask_irq(struct irq_data *data)
{
    pci_msi_update_mask(data, true);
}
EXPORT_SYMBOL_GPL(pci_msi_mask_irq);

void pci_msi_unmask_irq(struct irq_data *data)
{
    pci_msi_update_mask(data, false);
}
EXPORT_SYMBOL_GPL(pci_msi_unmask_irq);

void __pci_read_msi_msg(struct msi_desc *entry, struct msi_msg *msg)
{
    struct pci_dev *dev = to_pci_dev(entry->dev);
    if (entry->pci.msi_attrib.is_virtual) {
        *msg = entry->msg;
    } else if (entry->pci.msi_attrib.is_msix) {
        void __iomem *addr = msix_entry_addr(entry);
        msg->address_lo = readl(addr + PCI_MSIX_ENTRY_LOWER_ADDR);
        msg->address_hi = readl(addr + PCI_MSIX_ENTRY_UPPER_ADDR);
        msg->data = readl(addr + PCI_MSIX_ENTRY_DATA);
    } else {
        u16 data = 0;
        bool wide = entry->pci.msi_attrib.is_64;
        int cap = dev->msi_cap;
        pci_read_config_dword(dev, cap + PCI_MSI_ADDRESS_LO, &msg->address_lo);
        msg->address_hi = 0;
        if (wide) pci_read_config_dword(dev, cap + PCI_MSI_ADDRESS_HI, &msg->address_hi);
        pci_read_config_word(dev, cap + (wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32), &data);
        msg->data = data;
    }
}
EXPORT_SYMBOL_GPL(__pci_read_msi_msg);

/** @brief Serialize live routing changes with vector masking. Flush posted
 * table writes before returning an already active vector to the device. */
void __pci_write_msi_msg(struct msi_desc *entry, struct msi_msg *msg)
{
    struct pci_dev *dev = to_pci_dev(entry->dev);
    unsigned long flags;
    raw_spin_lock_irqsave(&dev->msi_lock, flags);
    if (!entry->pci.msi_attrib.is_msix) {
        int cap = dev->msi_cap;
        bool wide = entry->pci.msi_attrib.is_64;
        int offset = cap + (wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32);
        if (entry->pci.msi_attrib.can_mask)
            pci_write_config_dword(dev, entry->pci.mask_pos, UINT32_MAX);
        pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_LO, msg->address_lo);
        if (wide) pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_HI, msg->address_hi);
        pci_write_config_word(dev, offset, msg->data);
        if (entry->pci.msi_attrib.can_mask)
            pci_write_config_dword(dev, entry->pci.mask_pos, entry->pci.msi_mask);
        u16 flush;
        pci_read_config_word(dev, offset, &flush);
    } else if (!entry->pci.msi_attrib.is_virtual) {
        void __iomem *addr = msix_entry_addr(entry);
        u32 ctrl = entry->pci.msix_ctrl;
        bool unmasked = !(ctrl & PCI_MSIX_ENTRY_CTRL_MASKBIT);
        if (unmasked) msix_write_vector_ctrl(entry, ctrl | PCI_MSIX_ENTRY_CTRL_MASKBIT);
        writel(msg->address_lo, addr + PCI_MSIX_ENTRY_LOWER_ADDR);
        writel(msg->address_hi, addr + PCI_MSIX_ENTRY_UPPER_ADDR);
        writel(msg->data, addr + PCI_MSIX_ENTRY_DATA);
        readl(addr + PCI_MSIX_ENTRY_DATA);
        if (unmasked) msix_write_vector_ctrl(entry, ctrl);
    }
    entry->msg = *msg;
    raw_spin_unlock_irqrestore(&dev->msi_lock, flags);
    if (entry->write_msi_msg) entry->write_msi_msg(entry, entry->write_msi_msg_data);
}
EXPORT_SYMBOL_GPL(__pci_write_msi_msg);

void pci_write_msi_msg(unsigned int irq, struct msi_msg *msg)
{
    struct msi_desc *entry = irq_get_msi_desc(irq);
    if (entry) __pci_write_msi_msg(entry, msg);
}
EXPORT_SYMBOL_GPL(pci_write_msi_msg);

static void pci_msi_release(void *data)
{
    struct pci_dev *dev = data;
    pci_free_irq_vectors(dev);
    dev->msi_devres = false;
}

static int pci_setup_msi_context(struct pci_dev *dev)
{
    if (!dev_get_msi_domain(&dev->dev) || dev->no_msi) return -EINVAL;
    int rc = msi_setup_device_data(&dev->dev);
    if (rc || dev->msi_devres) return rc;
    dev->msi_devres = true;
    return devm_add_action_or_reset(&dev->dev, pci_msi_release, dev);
}

static void pci_intx_for_msi(struct pci_dev *dev, bool enable)
{
    if (!dev->broken_intx_masking) pci_intx(dev, enable);
}

void pci_msi_shutdown(struct pci_dev *dev)
{
    if (!dev->msi_enabled) return;
    msi_lock_descs(&dev->dev);
    struct msi_desc *entry = msi_first_desc(&dev->dev, MSI_DESC_ASSOCIATED);
    update_control(dev, dev->msi_cap + PCI_MSI_FLAGS, PCI_MSI_FLAGS_ENABLE, 0);
    if (entry) {
        dev->irq = entry->pci.msi_attrib.default_irq;
        if (entry->pci.msi_attrib.can_mask) {
            entry->pci.msi_mask = 0;
            pci_write_config_dword(dev, entry->pci.mask_pos, 0);
        }
    }
    dev->msi_enabled = false;
    pci_intx_for_msi(dev, true);
    msi_unlock_descs(&dev->dev);
}

void pci_msix_shutdown(struct pci_dev *dev)
{
    if (!dev->msix_enabled) return;
    msi_lock_descs(&dev->dev);
    struct msi_desc *entry;
    msi_for_each_desc(entry, &dev->dev, MSI_DESC_ASSOCIATED)
        pci_msi_mask_irq(irq_get_irq_data(entry->irq));
    update_control(dev, dev->msix_cap + PCI_MSIX_FLAGS, PCI_MSIX_FLAGS_ENABLE, 0);
    dev->msix_enabled = false;
    pci_intx_for_msi(dev, true);
    msi_unlock_descs(&dev->dev);
}

void pci_free_msi_irqs(struct pci_dev *dev)
{
    msi_domain_free_irqs_all(&dev->dev, MSI_DEFAULT_DOMAIN);
    msi_remove_device_irq_domain(&dev->dev, MSI_DEFAULT_DOMAIN);
    if (dev->msix_base) {
        pci_iounmap(dev, dev->msix_base);
        dev->msix_base = NULL;
    }
}

static int msi_capability_init(struct pci_dev *dev, unsigned int nvec, struct irq_affinity *affd)
{
    int cap = dev->msi_cap;
    u16 ctrl;
    if (pci_read_config_word(dev, cap + PCI_MSI_FLAGS, &ctrl)) return -EIO;
    unsigned int order = __builtin_ctz(nvec);
    int rc = update_control(dev, cap + PCI_MSI_FLAGS, PCI_MSI_FLAGS_ENABLE | PCI_MSI_FLAGS_QSIZE,
                            order << 4);
    if (rc) return rc;
    if (!pci_setup_msi_device_domain(dev)) return -ENOMEM;
    struct msi_desc init = { .nvec_used = nvec };
    init.pci.msi_attrib.is_64 = !!(ctrl & PCI_MSI_FLAGS_64BIT);
    init.pci.msi_attrib.can_mask = !!(ctrl & PCI_MSI_FLAGS_MASKBIT);
    init.pci.msi_attrib.default_irq = dev->irq;
    init.pci.msi_attrib.multiple = order;
    init.pci.msi_attrib.multi_cap = (ctrl & PCI_MSI_FLAGS_QMASK) >> 1;
    init.pci.mask_pos = cap + (init.pci.msi_attrib.is_64 ? PCI_MSI_MASK_64 : PCI_MSI_MASK_32);
    u32 saved_mask = 0;
    if (init.pci.msi_attrib.can_mask) {
        if (pci_read_config_dword(dev, init.pci.mask_pos, &saved_mask)) {
            rc = -EIO;
            goto fail;
        }
        init.pci.msi_mask = UINT32_MAX;
    }
    if (affd) init.affinity = irq_create_affinity_masks(nvec, affd);
    msi_lock_descs(&dev->dev);
    rc = msi_insert_msi_desc(&dev->dev, &init);
    kfree(init.affinity);
    if (!rc) rc = msi_domain_alloc_irqs_all_locked(&dev->dev, MSI_DEFAULT_DOMAIN, nvec);
    msi_unlock_descs(&dev->dev);
    if (rc) goto fail;
    pci_intx_for_msi(dev, false);
    rc = update_control(dev, cap + PCI_MSI_FLAGS, 0, PCI_MSI_FLAGS_ENABLE);
    if (rc) {
        pci_intx_for_msi(dev, true);
        goto fail;
    }
    dev->irq = msi_get_virq(&dev->dev, 0);
    dev->msi_enabled = true;
    return nvec;
fail:
    pci_free_msi_irqs(dev);
    if (init.pci.msi_attrib.can_mask) pci_write_config_dword(dev, init.pci.mask_pos, saved_mask);
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS, ctrl & ~PCI_MSI_FLAGS_ENABLE);
    return rc;
}

int __pci_enable_msi_range(struct pci_dev *dev, int minvec, int maxvec, struct irq_affinity *affd)
{
    if (!dev || minvec < 1 || !dev->msi_cap || pci_dev_msi_enabled(dev)) return -EINVAL;
    if (maxvec < minvec) return -ERANGE;
    int avail = pci_msi_vec_count(dev);
    if (avail < 0) return avail;
    if (avail < minvec) return -ENOSPC;
    if (avail > maxvec) avail = maxvec;
    if (affd) avail = irq_calc_affinity_vectors(minvec, avail, affd);
    if (avail < minvec) return -ENOSPC;
    int rc = pci_setup_msi_context(dev);
    if (rc) return rc;
    for (int count = 1 << (31 - __builtin_clz((unsigned int)avail)); count >= minvec; count >>= 1) {
        rc = msi_capability_init(dev, count, affd);
        if (rc != -ENOSPC) return rc;
    }
    return -ENOSPC;
}

static bool msix_region_valid(struct pci_dev *dev, unsigned int bar, u64 offset, u64 size)
{
    if (bar >= PCI_STD_NUM_BARS || !(pci_resource_flags(dev, bar) & IORESOURCE_MEM) ||
        !pci_resource_start(dev, bar)) return false;
    u64 length = pci_resource_len(dev, bar);
    return offset <= length && size <= length - offset;
}

static int msix_map_region(struct pci_dev *dev, unsigned int nvec)
{
    u32 table, pba;
    if (pci_read_config_dword(dev, dev->msix_cap + PCI_MSIX_TABLE, &table) ||
        pci_read_config_dword(dev, dev->msix_cap + PCI_MSIX_PBA, &pba)) return -EIO;
    unsigned int bar = table & PCI_MSIX_TABLE_BIR, pbar = pba & PCI_MSIX_PBA_BIR;
    u64 offset = table & PCI_MSIX_TABLE_OFFSET, pending = pba & PCI_MSIX_PBA_OFFSET;
    u64 size = nvec * PCI_MSIX_ENTRY_SIZE, psize = ((nvec + 63) / 64) * sizeof(u64);
    if (!msix_region_valid(dev, bar, offset, size) || !msix_region_valid(dev, pbar, pending, psize) ||
        (bar == pbar && offset < pending + psize && pending < offset + size)) return -EINVAL;
    dev->msix_base = pci_iomap_range(dev, bar, offset, size);
    return dev->msix_base ? 0 : -ENOMEM;
}

struct msi_map pci_msix_alloc_irq_at_locked(struct pci_dev *dev, unsigned int index,
                                           const struct irq_affinity_desc *affdesc)
{
    struct irq_domain *domain = pci_msi_get_device_domain(dev);
    unsigned int size = msi_get_domain_info(domain)->hwsize;
    int count = pci_msix_vec_count(dev);
    if (count < 0) return (struct msi_map){ .index = count };
    if (index == MSI_ANY_INDEX) {
        struct msi_desc *iter;
        index = 0;
        msi_for_each_desc(iter, &dev->dev, MSI_DESC_ALL) {
            if (index != iter->msi_index) break;
            ++index;
        }
        if (index >= size) return (struct msi_map){ .index = -ENOSPC };
    }
    if (index >= size) return (struct msi_map){ .index = -ERANGE };
    struct msi_desc init = { .nvec_used = 1, .msi_index = index };
    init.pci.msi_attrib.is_msix = 1;
    init.pci.msi_attrib.is_64 = 1;
    init.pci.msi_attrib.default_irq = dev->irq;
    init.pci.msi_attrib.is_virtual = index >= (unsigned int)count;
    init.pci.msi_attrib.can_mask = !init.pci.msi_attrib.is_virtual;
    init.pci.mask_base = dev->msix_base;
    if (init.pci.msi_attrib.can_mask)
        init.pci.msix_ctrl = readl(msix_entry_addr(&init) + PCI_MSIX_ENTRY_VECTOR_CTRL);
    init.affinity = (struct irq_affinity_desc *)affdesc;
    int rc = msi_insert_msi_desc(&dev->dev, &init);
    if (rc) return (struct msi_map){ .index = rc };
    rc = msi_domain_alloc_irqs_range_locked(&dev->dev, MSI_DEFAULT_DOMAIN, index, index);
    if (rc) {
        msi_free_msi_descs_range(&dev->dev, index, index);
        return (struct msi_map){ .index = rc };
    }
    return (struct msi_map){ .index = index, .virq = irq_find_mapping(domain, index) };
}

static int msix_capability_init(struct pci_dev *dev, struct msix_entry *entries,
                                int count, int physical, struct irq_affinity *affd)
{
    int pos = dev->msix_cap + PCI_MSIX_FLAGS;
    u16 saved;
    if (pci_read_config_word(dev, pos, &saved)) return -EIO;
    int rc = msix_map_region(dev, physical);
    if (rc) return rc;
    if (!pci_setup_msix_device_domain(dev, count > physical ? count : physical)) {
        rc = -ENOMEM;
        goto fail;
    }
    rc = update_control(dev, pos, 0, PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
    if (rc) goto fail;
    /* A partial allocation must leave even the unused table slots masked
     * when the function mask is eventually lifted. */
    void __iomem *ctrl = dev->msix_base + PCI_MSIX_ENTRY_VECTOR_CTRL;
    for (int i = 0; i < physical; ++i, ctrl += PCI_MSIX_ENTRY_SIZE)
        writel(readl(ctrl) | PCI_MSIX_ENTRY_CTRL_MASKBIT, ctrl);
    readl(dev->msix_base + PCI_MSIX_ENTRY_VECTOR_CTRL);
    struct irq_affinity_desc *masks = affd ? irq_create_affinity_masks(count, affd) : NULL;
    msi_lock_descs(&dev->dev);
    for (int i = 0; i < count; ++i) {
        unsigned int index = entries ? entries[i].entry : i;
        struct msi_map map = pci_msix_alloc_irq_at_locked(dev, index, masks ? &masks[i] : NULL);
        if (map.index < 0) {
            rc = map.index;
            break;
        }
    }
    msi_unlock_descs(&dev->dev);
    kfree(masks);
    if (rc) goto fail;
    pci_intx_for_msi(dev, false);
    rc = update_control(dev, pos, PCI_MSIX_FLAGS_MASKALL, PCI_MSIX_FLAGS_ENABLE);
    if (rc) {
        pci_intx_for_msi(dev, true);
        goto fail;
    }
    dev->msix_enabled = true;
    if (entries)
        for (int i = 0; i < count; ++i) entries[i].vector = msi_get_virq(&dev->dev, entries[i].entry);
    return count;
fail:
    pci_write_config_word(dev, pos, saved & ~PCI_MSIX_FLAGS_ENABLE);
    pci_free_msi_irqs(dev);
    return rc;
}

int __pci_enable_msix_range(struct pci_dev *dev, struct msix_entry *entries, int minvec,
                            int maxvec, struct irq_affinity *affd, int flags)
{
    if (!dev || minvec < 1 || !dev->msix_cap || pci_dev_msi_enabled(dev)) return -EINVAL;
    if (maxvec < minvec) return -ERANGE;
    int physical = pci_msix_vec_count(dev);
    if (physical < 0) return physical;
    int count = maxvec;
    if (count > physical && !(flags & PCI_IRQ_VIRTUAL)) count = physical;
    if (count > (int)MSI_MAX_INDEX + 1) return -ERANGE;
    if (count < minvec) return -ENOSPC;
    if (entries) {
        DECLARE_BITMAP(used, 2048) = {0};
        for (int i = 0; i < count; ++i) {
            unsigned int index = entries[i].entry;
            if (index >= (unsigned int)physical || test_and_set_bit(index, used)) return -EINVAL;
        }
    }
    int rc = pci_setup_msi_context(dev);
    if (rc) return rc;
    if (affd) count = irq_calc_affinity_vectors(minvec, count, affd);
    while (count >= minvec) {
        rc = msix_capability_init(dev, entries, count, physical, affd);
        if (rc != -ENOSPC || count == minvec) return rc;
        count /= 2;
        if (count < minvec) count = minvec;
    }
    return -ENOSPC;
}

/** @brief Reprogram message addresses, vector masks and mode after a PCI reset. */
void pci_restore_msi_state(struct pci_dev *dev)
{
    if (!pci_dev_msi_enabled(dev)) return;
    msi_lock_descs(&dev->dev);
    pci_intx_for_msi(dev, false);
    if (dev->msix_enabled) {
        struct msi_desc *entry;
        int pos = dev->msix_cap + PCI_MSIX_FLAGS;
        update_control(dev, pos, 0, PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
        msi_for_each_desc(entry, &dev->dev, MSI_DESC_ASSOCIATED) {
            __pci_write_msi_msg(entry, &entry->msg);
            if (!entry->pci.msi_attrib.is_virtual) msix_write_vector_ctrl(entry, entry->pci.msix_ctrl);
        }
        update_control(dev, pos, PCI_MSIX_FLAGS_MASKALL, 0);
    } else {
        struct msi_desc *entry = msi_first_desc(&dev->dev, MSI_DESC_ASSOCIATED);
        if (entry) {
            int pos = dev->msi_cap + PCI_MSI_FLAGS;
            update_control(dev, pos, PCI_MSI_FLAGS_ENABLE | PCI_MSI_FLAGS_QSIZE,
                           entry->pci.msi_attrib.multiple << 4);
            __pci_write_msi_msg(entry, &entry->msg);
            update_control(dev, pos, 0, PCI_MSI_FLAGS_ENABLE);
        }
    }
    msi_unlock_descs(&dev->dev);
}
EXPORT_SYMBOL_GPL(pci_restore_msi_state);
