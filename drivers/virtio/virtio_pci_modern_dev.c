/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/virtio_pci_modern.h>
#include <linux/dma-mapping.h>
#include <asm/processor.h>

struct vp_region {
    u8 bar;
    u32 offset, length;
};

static int vp_find_regions(struct virtio_pci_modern_device *m, struct vp_region *reg)
{
    struct pci_dev *pdev = m->pci_dev;
    unsigned int budget = 48;
    for (u8 pos = pci_find_capability(pdev, PCI_CAP_ID_VNDR); pos;
         pos = pci_find_next_capability(pdev, pos, PCI_CAP_ID_VNDR)) {
        u8 len, type, bar;
        u32 off, size;
        if (!budget-- || pos > 256 - sizeof(struct virtio_pci_cap) ||
            pci_read_config_byte(pdev, pos + 2, &len) ||
            pci_read_config_byte(pdev, pos + 3, &type))
            return -EINVAL;
        if (type < VIRTIO_PCI_CAP_COMMON_CFG || type > VIRTIO_PCI_CAP_DEVICE_CFG ||
            reg[type].length)
            continue;
        if (len < sizeof(struct virtio_pci_cap) || len > 256 - pos ||
            pci_read_config_byte(pdev, pos + 4, &bar) ||
            pci_read_config_dword(pdev, pos + 8, &off) ||
            pci_read_config_dword(pdev, pos + 12, &size))
            return -EINVAL;
        if (bar >= 6 || !(pci_resource_flags(pdev, bar) & IORESOURCE_MEM))
            continue;
        resource_size_t available = pci_resource_len(pdev, bar);
        if (!size || off >= available || size > available - off)
            return -EINVAL;
        if (type == VIRTIO_PCI_CAP_NOTIFY_CFG) {
            if (len < sizeof(struct virtio_pci_notify_cap) ||
                pci_read_config_dword(pdev, pos + 16, &m->notify_offset_multiplier))
                return -EINVAL;
            m->notify_map_cap = pos;
        }
        reg[type] = (struct vp_region) { .bar = bar, .offset = off, .length = size };
        m->modern_bars |= BIT(bar);
    }
    struct vp_region *common = &reg[VIRTIO_PCI_CAP_COMMON_CFG];
    struct vp_region *notify = &reg[VIRTIO_PCI_CAP_NOTIFY_CFG];
    if (!common->length || !notify->length || !reg[VIRTIO_PCI_CAP_ISR_CFG].length)
        return -ENODEV;
    if (common->length < sizeof(*m->common) || notify->length < 2 ||
        (common->offset & 3) || (notify->offset & 1) || (m->notify_offset_multiplier & 1))
        return -EINVAL;
    return 0;
}

void vp_modern_remove(struct virtio_pci_modern_device *m)
{
    if (m->device)
        pci_iounmap(m->pci_dev, m->device);
    if (m->notify_base)
        pci_iounmap(m->pci_dev, m->notify_base);
    if (m->isr)
        pci_iounmap(m->pci_dev, m->isr);
    if (m->common)
        pci_iounmap(m->pci_dev, m->common);
    pci_release_selected_regions(m->pci_dev, m->modern_bars);
    m->device = m->notify_base = NULL;
    m->isr = NULL;
    m->common = NULL;
    m->modern_bars = 0;
}
EXPORT_SYMBOL_GPL(vp_modern_remove);

static void __iomem *vp_map(struct pci_dev *dev, struct vp_region *reg)
{
    return pci_iomap_range(dev, reg->bar, reg->offset, reg->length);
}

int vp_modern_probe(struct virtio_pci_modern_device *m)
{
    struct pci_dev *pdev = m->pci_dev;
    if (m->device_id_check) {
        int ret = m->device_id_check(pdev);
        if (ret)
            return ret;
    } else if (pdev->device < 0x1000 || pdev->device > 0x107f) {
        return -ENODEV;
    } else {
        m->id.device = pdev->device < 0x1040 ? pdev->subsystem_device : pdev->device - 0x1040;
    }
    m->id.vendor = pdev->subsystem_vendor;
    struct vp_region regions[VIRTIO_PCI_CAP_DEVICE_CFG + 1] = {0};
    m->modern_bars = 0;
    int ret = vp_find_regions(m, regions);
    if (ret)
        return ret;
    ret = dma_set_mask_and_coherent(&pdev->dev, m->dma_mask ? m->dma_mask : DMA_BIT_MASK(64));
    if (ret)
        ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (ret)
        return ret;
    ret = pci_request_selected_regions(pdev, m->modern_bars, "virtio-pci");
    if (ret)
        return ret;
    struct vp_region *notify = &regions[VIRTIO_PCI_CAP_NOTIFY_CFG];
    m->notify_pa = pci_resource_start(pdev, notify->bar) + notify->offset;
    m->notify_len = notify->length;
    m->common_len = regions[VIRTIO_PCI_CAP_COMMON_CFG].length;
    m->device_len = regions[VIRTIO_PCI_CAP_DEVICE_CFG].length;
    m->common = vp_map(pdev, &regions[VIRTIO_PCI_CAP_COMMON_CFG]);
    m->isr = vp_map(pdev, &regions[VIRTIO_PCI_CAP_ISR_CFG]);
    m->notify_base = vp_map(pdev, notify);
    m->device = m->device_len ? vp_map(pdev, &regions[VIRTIO_PCI_CAP_DEVICE_CFG]) : NULL;
    if (!m->common || !m->isr || !m->notify_base || (m->device_len && !m->device)) {
        vp_modern_remove(m);
        return -ENOMEM;
    }
    return 0;
}
EXPORT_SYMBOL_GPL(vp_modern_probe);

static u64 read_features(__le32 __iomem *selector, __le32 __iomem *word)
{
    writel(0, selector);
    u64 bits = readl(word);
    writel(1, selector);
    return bits | ((u64)readl(word) << 32);
}

u64 vp_modern_get_features(struct virtio_pci_modern_device *m)
{
    return read_features(&m->common->device_feature_select, &m->common->device_feature);
}
EXPORT_SYMBOL_GPL(vp_modern_get_features);

u64 vp_modern_get_driver_features(struct virtio_pci_modern_device *m)
{
    return read_features(&m->common->guest_feature_select, &m->common->guest_feature);
}
EXPORT_SYMBOL_GPL(vp_modern_get_driver_features);

void vp_modern_set_features(struct virtio_pci_modern_device *m, u64 features)
{
    writel(0, &m->common->guest_feature_select);
    writel(features, &m->common->guest_feature);
    writel(1, &m->common->guest_feature_select);
    writel(features >> 32, &m->common->guest_feature);
}
EXPORT_SYMBOL_GPL(vp_modern_set_features);

u32 vp_modern_generation(struct virtio_pci_modern_device *m)
{
    return readb(&m->common->config_generation);
}
EXPORT_SYMBOL_GPL(vp_modern_generation);

u8 vp_modern_get_status(struct virtio_pci_modern_device *m)
{
    return readb(&m->common->device_status);
}
EXPORT_SYMBOL_GPL(vp_modern_get_status);

void vp_modern_set_status(struct virtio_pci_modern_device *m, u8 status)
{
    writeb(status, &m->common->device_status);
}
EXPORT_SYMBOL_GPL(vp_modern_set_status);

u16 vp_modern_queue_vector(struct virtio_pci_modern_device *m, u16 idx, u16 vector)
{
    writew(idx, &m->common->queue_select);
    writew(vector, &m->common->queue_msix_vector);
    return readw(&m->common->queue_msix_vector);
}
EXPORT_SYMBOL_GPL(vp_modern_queue_vector);

u16 vp_modern_config_vector(struct virtio_pci_modern_device *m, u16 vector)
{
    writew(vector, &m->common->msix_config);
    return readw(&m->common->msix_config);
}
EXPORT_SYMBOL_GPL(vp_modern_config_vector);

void vp_modern_queue_address(struct virtio_pci_modern_device *m, u16 idx,
                             u64 desc, u64 driver, u64 device)
{
    struct virtio_pci_common_cfg __iomem *cfg = m->common;
    writew(idx, &cfg->queue_select);
    writel(desc, &cfg->queue_desc_lo);
    writel(desc >> 32, &cfg->queue_desc_hi);
    writel(driver, &cfg->queue_avail_lo);
    writel(driver >> 32, &cfg->queue_avail_hi);
    writel(device, &cfg->queue_used_lo);
    writel(device >> 32, &cfg->queue_used_hi);
}
EXPORT_SYMBOL_GPL(vp_modern_queue_address);

void vp_modern_set_queue_enable(struct virtio_pci_modern_device *m, u16 idx, bool enable)
{
    writew(idx, &m->common->queue_select);
    writew(enable, &m->common->queue_enable);
}
EXPORT_SYMBOL_GPL(vp_modern_set_queue_enable);

bool vp_modern_get_queue_enable(struct virtio_pci_modern_device *m, u16 idx)
{
    writew(idx, &m->common->queue_select);
    return !!readw(&m->common->queue_enable);
}
EXPORT_SYMBOL_GPL(vp_modern_get_queue_enable);

void vp_modern_set_queue_size(struct virtio_pci_modern_device *m, u16 idx, u16 size)
{
    writew(idx, &m->common->queue_select);
    writew(size, &m->common->queue_size);
}
EXPORT_SYMBOL_GPL(vp_modern_set_queue_size);

u16 vp_modern_get_queue_size(struct virtio_pci_modern_device *m, u16 idx)
{
    writew(idx, &m->common->queue_select);
    return readw(&m->common->queue_size);
}
EXPORT_SYMBOL_GPL(vp_modern_get_queue_size);

u16 vp_modern_get_num_queues(struct virtio_pci_modern_device *m)
{
    return readw(&m->common->num_queues);
}
EXPORT_SYMBOL_GPL(vp_modern_get_num_queues);

void __iomem *vp_modern_map_vq_notify(struct virtio_pci_modern_device *m,
                                       u16 idx, resource_size_t *pa)
{
    writew(idx, &m->common->queue_select);
    u64 offset = (u64)readw(&m->common->queue_notify_off) * m->notify_offset_multiplier;
    if (offset + 2 > m->notify_len)
        return NULL;
    if (pa)
        *pa = m->notify_pa + offset;
    return (u8 __iomem *)m->notify_base + offset;
}
EXPORT_SYMBOL_GPL(vp_modern_map_vq_notify);

int vp_modern_get_queue_reset(struct virtio_pci_modern_device *m, u16 idx)
{
    if (m->common_len < VIRTIO_PCI_COMMON_Q_RESET + 2)
        return 0;
    struct virtio_pci_modern_common_cfg __iomem *cfg = (void *)m->common;
    writew(idx, &cfg->cfg.queue_select);
    return readw(&cfg->queue_reset);
}
EXPORT_SYMBOL_GPL(vp_modern_get_queue_reset);

void vp_modern_set_queue_reset(struct virtio_pci_modern_device *m, u16 idx)
{
    if (m->common_len < VIRTIO_PCI_COMMON_Q_RESET + 2)
        return;
    struct virtio_pci_modern_common_cfg __iomem *cfg = (void *)m->common;
    writew(idx, &cfg->cfg.queue_select);
    writew(1, &cfg->queue_reset);
    for (unsigned int i = 0; i < 1000000; ++i) {
        if (!readw(&cfg->queue_reset) && !readw(&cfg->cfg.queue_enable))
            break;
        cpu_relax();
    }
}
EXPORT_SYMBOL_GPL(vp_modern_set_queue_reset);

u16 vp_modern_avq_num(struct virtio_pci_modern_device *m)
{
    struct virtio_pci_modern_common_cfg __iomem *cfg = (void *)m->common;
    return m->common_len >= sizeof(*cfg) ? readw(&cfg->admin_queue_num) : 0;
}
EXPORT_SYMBOL_GPL(vp_modern_avq_num);

u16 vp_modern_avq_index(struct virtio_pci_modern_device *m)
{
    struct virtio_pci_modern_common_cfg __iomem *cfg = (void *)m->common;
    return m->common_len >= sizeof(*cfg) ? readw(&cfg->admin_queue_index) : 0;
}
EXPORT_SYMBOL_GPL(vp_modern_avq_index);
