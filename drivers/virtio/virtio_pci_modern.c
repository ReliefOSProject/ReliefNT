/* SPDX-License-Identifier: Apache-2.0 */
#include "virtio_pci_common.h"
#include <linux/printk.h>
#include <asm/processor.h>

static struct virtio_pci_modern_device *to_mdev(struct virtio_device *dev)
{
    return &to_vp_device(dev)->mdev;
}

static u64 vp_get_features(struct virtio_device *dev)
{
    return vp_modern_get_features(to_mdev(dev));
}

static int vp_finalize_features(struct virtio_device *dev)
{
    struct virtio_pci_modern_device *m = to_mdev(dev);
    bool reset = __virtio_test_bit(dev, VIRTIO_F_RING_RESET);
    vring_transport_features(dev);
    if (!virtio_has_feature(dev, VIRTIO_F_VERSION_1))
        return -EINVAL;
    if (reset) {
        if (m->common_len < VIRTIO_PCI_COMMON_Q_RESET + sizeof(u16))
            return -EINVAL;
        __virtio_set_bit(dev, VIRTIO_F_RING_RESET);
    }
    vp_modern_set_features(m, dev->features);
    return 0;
}

static void vp_get(struct virtio_device *dev, unsigned int offset, void *buf, unsigned int len)
{
    struct virtio_pci_modern_device *m = to_mdev(dev);
    if (offset > m->device_len || len > m->device_len - offset) {
        __builtin_memset(buf, 0, len);
        return;
    }
    u8 __iomem *ptr = (u8 __iomem *)m->device + offset;
    u64 value;
    switch (len) {
    case 1: value = readb(ptr); break;
    case 2: value = readw(ptr); break;
    case 4: value = readl(ptr); break;
    case 8:
        value = readl(ptr);
        value |= (u64)readl(ptr + 4) << 32;
        break;
    default:
        for (unsigned int i = 0; i < len; ++i)
            ((u8 *)buf)[i] = readb(ptr + i);
        return;
    }
    __builtin_memcpy(buf, &value, len);
}

static void vp_set(struct virtio_device *dev, unsigned int offset, const void *buf, unsigned int len)
{
    struct virtio_pci_modern_device *m = to_mdev(dev);
    if (offset > m->device_len || len > m->device_len - offset)
        return;
    u8 __iomem *ptr = (u8 __iomem *)m->device + offset;
    u64 value = 0;
    if (len <= sizeof(value))
        __builtin_memcpy(&value, buf, len);
    switch (len) {
    case 1: writeb(value, ptr); break;
    case 2: writew(value, ptr); break;
    case 4: writel(value, ptr); break;
    case 8:
        writel(value, ptr);
        writel(value >> 32, ptr + 4);
        break;
    default:
        for (unsigned int i = 0; i < len; ++i)
            writeb(((const u8 *)buf)[i], ptr + i);
    }
}

static u32 vp_generation(struct virtio_device *dev)
{
    return vp_modern_generation(to_mdev(dev));
}

static u8 vp_get_status(struct virtio_device *dev)
{
    return vp_modern_get_status(to_mdev(dev));
}

static void vp_set_status(struct virtio_device *dev, u8 status)
{
    if (status & VIRTIO_CONFIG_S_DRIVER_OK)
        mb();
    vp_modern_set_status(to_mdev(dev), status);
}

static void vp_reset(struct virtio_device *dev)
{
    struct virtio_pci_modern_device *m = to_mdev(dev);
    vp_modern_set_status(m, 0);
    for (unsigned int tries = 0; vp_modern_get_status(m); ++tries) {
        if (tries == 10000000 || pci_dev_is_disconnected(m->pci_dev)) {
            virtio_break_device(dev);
            pci_clear_master(m->pci_dev);
            pr_err("%s: reset did not complete\n", dev_name(&dev->dev));
            break;
        }
        cpu_relax();
    }
    vp_synchronize_vectors(dev);
}

static bool vp_notify(struct virtqueue *vq)
{
    if (virtio_has_feature(vq->vdev, VIRTIO_F_NOTIFICATION_DATA))
        writel(vring_notification_data(vq), vq->priv);
    else
        writew(vq->index, vq->priv);
    return true;
}

static int vp_activate_vq(struct virtqueue *vq)
{
    struct virtio_pci_device *vp = to_vp_device(vq->vdev);
    struct virtio_pci_modern_device *m = &vp->mdev;
    u16 index = vq->index;
    vp_modern_set_queue_size(m, index, virtqueue_get_vring_size(vq));
    vp_modern_queue_address(m, index, virtqueue_get_desc_addr(vq),
                            virtqueue_get_avail_addr(vq), virtqueue_get_used_addr(vq));
    u16 vector = vp->vqs[index]->msix_vector;
    if (vector != VIRTIO_MSI_NO_VECTOR && vp_modern_queue_vector(m, index, vector) != vector)
        return -EBUSY;
    return 0;
}

struct virtqueue *vp_setup_vq(struct virtio_pci_device *vp, unsigned int index,
                              struct virtqueue_info *info)
{
    struct virtio_pci_modern_device *m = &vp->mdev;
    if (index >= vp_modern_get_num_queues(m) || vp_modern_get_queue_enable(m, index))
        return ERR_PTR(-ENOENT);
    unsigned int n = vp_modern_get_queue_size(m, index);
    if (!n)
        return ERR_PTR(-ENOENT);
    if ((n & (n - 1)) || n > 32768)
        return ERR_PTR(-EINVAL);

    resource_size_t pa;
    void __iomem *notify = vp_modern_map_vq_notify(m, index, &pa);
    if (!notify || (__virtio_test_bit(&vp->vdev, VIRTIO_F_NOTIFICATION_DATA) &&
                    ((pa & 3) || pa - m->notify_pa + 4 > m->notify_len)))
        return ERR_PTR(-EINVAL);
    struct virtqueue *vq = vring_create_virtqueue(index, n, VIRTIO_PCI_VRING_ALIGN,
                                                  &vp->vdev, true, true, info->ctx,
                                                  vp_notify, info->callback, info->name);
    if (!vq)
        return ERR_PTR(-ENOMEM);
    vq->priv = notify;
    int ret = vp_activate_vq(vq);
    if (ret) {
        vring_del_virtqueue(vq);
        return ERR_PTR(ret);
    }
    return vq;
}

static int vp_disable_vq_and_reset(struct virtqueue *vq)
{
    struct virtio_pci_device *vp = to_vp_device(vq->vdev);
    if (!virtio_has_feature(vq->vdev, VIRTIO_F_RING_RESET))
        return -ENOENT;
    unsigned long flags;
    spin_lock_irqsave(&vp->lock, flags);
    vp_modern_set_queue_reset(&vp->mdev, vq->index);
    int busy = vp_modern_get_queue_reset(&vp->mdev, vq->index) ||
               vp_modern_get_queue_enable(&vp->mdev, vq->index);
    if (!busy)
        WRITE_ONCE(vq->reset, true);
    spin_unlock_irqrestore(&vp->lock, flags);
    if (busy)
        return -EBUSY;
    vp_synchronize_vectors(vq->vdev);
    return 0;
}

static int vp_enable_vq_after_reset(struct virtqueue *vq)
{
    struct virtio_pci_device *vp = to_vp_device(vq->vdev);
    if (!vq->reset)
        return -EBUSY;
    unsigned long flags;
    spin_lock_irqsave(&vp->lock, flags);
    int ret = vp_activate_vq(vq);
    if (!ret) {
        WRITE_ONCE(vq->reset, false);
        vp_modern_set_queue_enable(&vp->mdev, vq->index, true);
    }
    spin_unlock_irqrestore(&vp->lock, flags);
    return ret;
}

static bool vp_get_shm_region(struct virtio_device *dev, struct virtio_shm_region *region, u8 id)
{
    struct pci_dev *pdev = to_vp_device(dev)->pci_dev;
    unsigned int limit = 48;
    for (u8 cap = pci_find_capability(pdev, PCI_CAP_ID_VNDR); cap && limit--;
         cap = pci_find_next_capability(pdev, cap, PCI_CAP_ID_VNDR)) {
        u8 type, size, bar, region_id;
        if (cap > 256 - sizeof(struct virtio_pci_cap64) ||
            pci_read_config_byte(pdev, cap + 3, &type) ||
            type != VIRTIO_PCI_CAP_SHARED_MEMORY_CFG ||
            pci_read_config_byte(pdev, cap + 2, &size) ||
            size != sizeof(struct virtio_pci_cap64) ||
            pci_read_config_byte(pdev, cap + 5, &region_id) || region_id != id ||
            pci_read_config_byte(pdev, cap + 4, &bar) || bar >= 6 ||
            !(pci_resource_flags(pdev, bar) & IORESOURCE_MEM))
            continue;
        u32 off, len, off_hi, len_hi;
        if (pci_read_config_dword(pdev, cap + 8, &off) ||
            pci_read_config_dword(pdev, cap + 12, &len) ||
            pci_read_config_dword(pdev, cap + 16, &off_hi) ||
            pci_read_config_dword(pdev, cap + 20, &len_hi))
            return false;
        u64 start = off | (u64)off_hi << 32;
        u64 bytes = len | (u64)len_hi << 32;
        resource_size_t total = pci_resource_len(pdev, bar);
        if (start > total || bytes > total - start)
            return false;
        region->addr = pci_resource_start(pdev, bar) + start;
        region->len = bytes;
        return true;
    }
    return false;
}

#define VP_CONFIG_OPS \
    .generation = vp_generation, .get_status = vp_get_status, .set_status = vp_set_status, \
    .reset = vp_reset, .find_vqs = vp_find_vqs, .del_vqs = vp_del_vqs, \
    .set_vq_affinity = vp_set_vq_affinity, .get_vq_affinity = vp_get_vq_affinity, \
    .synchronize_cbs = vp_synchronize_vectors, .get_features = vp_get_features, \
    .finalize_features = vp_finalize_features, .bus_name = vp_bus_name, \
    .get_shm_region = vp_get_shm_region, .disable_vq_and_reset = vp_disable_vq_and_reset, \
    .enable_vq_after_reset = vp_enable_vq_after_reset

static const struct virtio_config_ops virtio_pci_config_ops = {
    VP_CONFIG_OPS, .get = vp_get, .set = vp_set,
};
static const struct virtio_config_ops virtio_pci_config_nodev_ops = { VP_CONFIG_OPS };

int virtio_pci_modern_probe(struct virtio_pci_device *vp)
{
    vp->mdev.pci_dev = vp->pci_dev;
    int ret = vp_modern_probe(&vp->mdev);
    if (!ret) {
        vp->vdev.id = vp->mdev.id;
        vp->vdev.config = vp->mdev.device ? &virtio_pci_config_ops : &virtio_pci_config_nodev_ops;
    }
    return ret;
}

void virtio_pci_modern_remove(struct virtio_pci_device *vp)
{
    vp_modern_remove(&vp->mdev);
}
