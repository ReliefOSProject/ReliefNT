/* SPDX-License-Identifier: Apache-2.0 */
#include "virtio_pci_common.h"
#include <linux/hardirq.h>
#include <linux/printk.h>
#include <linux/sprintf.h>

const char *vp_bus_name(struct virtio_device *dev)
{
    return pci_name(to_vp_device(dev)->pci_dev);
}

void vp_synchronize_vectors(struct virtio_device *dev)
{
    struct virtio_pci_device *vp = to_vp_device(dev);
    if (vp->intx_enabled) synchronize_irq(vp->pci_dev->irq);
    for (unsigned int i = 0; i < vp->msix_vectors; ++i)
        synchronize_irq(pci_irq_vector(vp->pci_dev, i));
}

static irqreturn_t vp_vring_interrupt(int irq, void *data)
{
    struct virtio_pci_device *vp = data;
    struct virtio_pci_vq_info *info;
    irqreturn_t result = IRQ_NONE;
    spin_lock(&vp->lock);
    list_for_each_entry(info, &vp->virtqueues, node)
        if (vring_interrupt(irq, info->vq) == IRQ_HANDLED) result = IRQ_HANDLED;
    spin_unlock(&vp->lock);
    return result;
}

static irqreturn_t vp_config_changed(int irq, void *data)
{
    struct virtio_pci_device *vp = data;
    struct virtio_pci_vq_info *info;
    virtio_config_changed(&vp->vdev);
    spin_lock(&vp->lock);
    list_for_each_entry(info, &vp->slow_virtqueues, node)
        vring_interrupt(irq, info->vq);
    spin_unlock(&vp->lock);
    return IRQ_HANDLED;
}

static irqreturn_t vp_interrupt(int irq, void *data)
{
    struct virtio_pci_device *vp = data;
    u8 status = readb(vp->isr);
    if (!status) return IRQ_NONE;
    if (status & VIRTIO_PCI_ISR_CONFIG) vp_config_changed(irq, vp);
    vp_vring_interrupt(irq, vp);
    return IRQ_HANDLED;
}

static int vp_request_msix_vectors(struct virtio_pci_device *vp, unsigned int count,
                                    bool per_vq, struct irq_affinity *desc)
{
    const char *name = dev_name(&vp->vdev.dev);
    vp->msix_names = kcalloc(count, sizeof(*vp->msix_names), GFP_KERNEL);
    vp->msix_affinity_masks = kcalloc(count, sizeof(*vp->msix_affinity_masks), GFP_KERNEL);
    if (!vp->msix_names || !vp->msix_affinity_masks) return -ENOMEM;
    unsigned int flags = PCI_IRQ_MSIX;
    if (desc) {
        ++desc->pre_vectors;
        flags |= PCI_IRQ_AFFINITY;
    }
    int rc = pci_alloc_irq_vectors_affinity(vp->pci_dev, count, count, flags, desc);
    if (desc) --desc->pre_vectors;
    if (rc < 0) return rc;
    vp->msix_enabled = 1;
    vp->msix_vectors = count;
    vp->per_vq_vectors = per_vq;

    for (unsigned int i = 0; i < (per_vq ? 1u : 2u); ++i) {
        bool config = i == VP_MSIX_CONFIG_VECTOR;
        snprintf(vp->msix_names[i], sizeof(*vp->msix_names), "%s-%s",
                 name, config ? "config" : "virtqueues");
        rc = request_irq(pci_irq_vector(vp->pci_dev, i),
                         config ? vp_config_changed : vp_vring_interrupt, 0, vp->msix_names[i], vp);
        if (rc) return rc;
        ++vp->msix_used_vectors;
        if (config && vp_modern_config_vector(&vp->mdev, i) != i) return -EBUSY;
    }
    return 0;
}

static void vp_free_vectors(struct virtio_pci_device *vp)
{
    if (vp->intx_enabled) {
        free_irq(vp->pci_dev->irq, vp);
        vp->intx_enabled = 0;
    }
    if (vp->msix_enabled) {
        vp_modern_config_vector(&vp->mdev, VIRTIO_MSI_NO_VECTOR);
        struct virtqueue *vq;
        virtio_device_for_each_vq(&vp->vdev, vq) {
            struct virtio_pci_vq_info *info = vp->vqs[vq->index];
            unsigned int vector = info->msix_vector;
            if (vector == VIRTIO_MSI_NO_VECTOR) continue;
            vp_modern_queue_vector(&vp->mdev, vq->index, VIRTIO_MSI_NO_VECTOR);
            int irq = pci_irq_vector(vp->pci_dev, vector);
            irq_update_affinity_hint(irq, NULL);
            if (vp->per_vq_vectors && vector != VP_MSIX_CONFIG_VECTOR) free_irq(irq, vq);
        }
        for (unsigned int i = 0; i < vp->msix_used_vectors; ++i)
            free_irq(pci_irq_vector(vp->pci_dev, i), vp);
        pci_free_irq_vectors(vp->pci_dev);
        vp->msix_enabled = 0;
    }
    vp->msix_used_vectors = 0;
    vp->msix_vectors = 0;
    vp->per_vq_vectors = false;
    kfree(vp->msix_names);
    kfree(vp->msix_affinity_masks);
    vp->msix_names = NULL;
    vp->msix_affinity_masks = NULL;
}

void vp_del_vqs(struct virtio_device *dev)
{
    struct virtio_pci_device *vp = to_vp_device(dev);
    if (vp_modern_get_status(&vp->mdev) & VIRTIO_CONFIG_S_DRIVER_OK) {
        pr_err("%s: retaining queues while DMA is active\n", dev_name(&dev->dev));
        return;
    }
    vp_free_vectors(vp);
    struct virtqueue *vq, *tmp;
    list_for_each_entry_safe(vq, tmp, &dev->vqs, list) {
        struct virtio_pci_vq_info *info = vp->vqs[vq->index];
        list_del(&info->node);
        vring_del_virtqueue(vq);
        kfree(info);
    }
    kfree(vp->vqs);
    vp->vqs = NULL;
}

int vp_set_vq_affinity(struct virtqueue *vq, const struct cpumask *mask)
{
    struct virtio_pci_device *vp = to_vp_device(vq->vdev);
    if (!vq->callback) return -EINVAL;
    if (!vp->msix_enabled) return 0;
    unsigned int vector = vp->vqs[vq->index]->msix_vector;
    int irq = pci_irq_vector(vp->pci_dev, vector);
    if (irq < 0) return irq;
    if (!mask) return irq_update_affinity_hint(irq, NULL);
    cpumask_copy(vp->msix_affinity_masks[vector], mask);
    return irq_set_affinity_and_hint(irq, vp->msix_affinity_masks[vector]);
}

const struct cpumask *vp_get_vq_affinity(struct virtio_device *dev, int index)
{
    struct virtio_pci_device *vp = to_vp_device(dev);
    if (!vp->per_vq_vectors || index < 0) return NULL;
    struct virtqueue *vq;
    virtio_device_for_each_vq(dev, vq) {
        if (vq->index != (unsigned int)index) continue;
        unsigned int vector = vp->vqs[index]->msix_vector;
        if (!vector || vector == VIRTIO_MSI_NO_VECTOR) return NULL;
        return pci_irq_get_affinity(vp->pci_dev, vector);
    }
    return NULL;
}

static int vp_create_vq(struct virtio_pci_device *vp, unsigned int index,
                        struct virtqueue_info *spec, unsigned int vector, struct virtqueue **out)
{
    struct virtio_pci_vq_info *info = kzalloc(sizeof(*info), GFP_KERNEL);
    if (!info) return -ENOMEM;
    vp->vqs[index] = info;
    info->msix_vector = vector;
    INIT_LIST_HEAD(&info->node);
    struct virtqueue *vq = vp_setup_vq(vp, index, spec);
    if (IS_ERR(vq)) {
        vp->vqs[index] = NULL;
        kfree(info);
        return PTR_ERR(vq);
    }
    info->vq = vq;
    if (spec->callback && vp->per_vq_vectors) {
        char *name = vp->msix_names[vector];
        snprintf(name, sizeof(*vp->msix_names), "%s-%s", dev_name(&vp->vdev.dev), spec->name);
        int rc = request_irq(pci_irq_vector(vp->pci_dev, vector), vring_interrupt, 0, name, vq);
        if (rc) {
            vp_modern_queue_vector(&vp->mdev, index, VIRTIO_MSI_NO_VECTOR);
            info->msix_vector = VIRTIO_MSI_NO_VECTOR;
            return rc;
        }
    } else if (spec->callback) {
        unsigned long flags;
        spin_lock_irqsave(&vp->lock, flags);
        list_add_tail(&info->node, &vp->virtqueues);
        spin_unlock_irqrestore(&vp->lock, flags);
    }
    *out = vq;
    return 0;
}

/** @brief Allocate one configuration vector and one per interrupt-driven
 * queue. Fewer table entries use a shared queue vector, then shared INTx. */
int vp_find_vqs(struct virtio_device *dev, unsigned int nvqs, struct virtqueue *vqs[],
                struct virtqueue_info info[], struct irq_affinity *desc)
{
    struct virtio_pci_device *vp = to_vp_device(dev);
    if (vp->vqs || !list_empty(&dev->vqs)) return -EBUSY;
    if (!nvqs) return -EINVAL;
    unsigned int count = 1;
    for (unsigned int i = 0; i < nvqs; ++i) {
        vqs[i] = NULL;
        if (info[i].name && info[i].callback) ++count;
    }
    vp->vqs = kcalloc(nvqs, sizeof(*vp->vqs), GFP_KERNEL);
    if (!vp->vqs) return -ENOMEM;
    int rc = vp_request_msix_vectors(vp, count, true, desc);
    if (rc && count > 2) {
        vp_free_vectors(vp);
        rc = vp_request_msix_vectors(vp, 2, false, NULL);
    }
    if (rc) {
        vp_free_vectors(vp);
        rc = pci_alloc_irq_vectors(vp->pci_dev, 1, 1, PCI_IRQ_INTX);
        if (rc < 0) goto err;
        rc = request_irq(vp->pci_dev->irq, vp_interrupt, IRQF_SHARED, dev_name(&dev->dev), vp);
        if (rc) goto err;
        vp->intx_enabled = 1;
    }
    unsigned int index = 0, vector = VP_MSIX_VQ_VECTOR;
    for (unsigned int i = 0; i < nvqs; ++i) {
        if (!info[i].name) continue;
        unsigned int v = VIRTIO_MSI_NO_VECTOR;
        if (info[i].callback && vp->msix_enabled)
            v = vp->per_vq_vectors ? vector++ : VP_MSIX_VQ_VECTOR;
        rc = vp_create_vq(vp, index++, &info[i], v, &vqs[i]);
        if (rc) goto err;
    }
    struct virtqueue *vq;
    virtio_device_for_each_vq(dev, vq)
        vp_modern_set_queue_enable(&vp->mdev, vq->index, true);
    return 0;
err:
    vp_del_vqs(dev);
    for (unsigned int i = 0; i < nvqs; ++i) vqs[i] = NULL;
    return rc;
}

static void virtio_pci_release_dev(struct device *dev)
{
    struct virtio_pci_device *vp = to_vp_device(dev_to_virtio(dev));
    pci_dev_put(vp->pci_dev);
    kfree(vp);
}

static int virtio_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    if (pdev->device < 0x1000 || pdev->device > 0x107f)
        return -ENODEV;
    struct virtio_pci_device *vp = kzalloc(sizeof(*vp), GFP_KERNEL);
    if (!vp)
        return -ENOMEM;
    vp->pci_dev = pci_dev_get(pdev);
    INIT_LIST_HEAD(&vp->virtqueues);
    INIT_LIST_HEAD(&vp->slow_virtqueues);
    spin_lock_init(&vp->lock);
    vp->vdev.dev.parent = &pdev->dev;
    vp->vdev.dev.release = virtio_pci_release_dev;
    int ret = pci_enable_device_mem(pdev);
    if (ret)
        goto free;
    ret = virtio_pci_modern_probe(vp);
    if (ret)
        goto disable;
    vp->isr = vp->mdev.isr;
    pci_set_drvdata(pdev, vp);
    pci_set_master(pdev);
    if (!pdev->is_busmaster) {
        ret = -EIO;
        goto unmap;
    }
    ret = register_virtio_device(&vp->vdev);
    if (!ret)
        return 0;
    pci_clear_master(pdev);
    pci_set_drvdata(pdev, NULL);
    virtio_pci_modern_remove(vp);
    pci_disable_device(pdev);
    put_device(&vp->vdev.dev);
    return ret;
unmap:
    pci_set_drvdata(pdev, NULL);
    virtio_pci_modern_remove(vp);
disable:
    pci_disable_device(pdev);
free:
    virtio_pci_release_dev(&vp->vdev.dev);
    return ret;
}

static void virtio_pci_remove(struct pci_dev *pdev)
{
    struct virtio_pci_device *vp = pci_get_drvdata(pdev);
    struct virtio_device *dev = &vp->vdev;
    get_device(&dev->dev);
    if (pci_dev_is_disconnected(pdev))
        virtio_break_device(dev);
    unregister_virtio_device(dev);
    pci_set_drvdata(pdev, NULL);
    pci_clear_master(pdev);
    if (!list_empty(&dev->vqs)) {
        virtio_reset_device(dev);
        vp_del_vqs(dev);
        if (!list_empty(&dev->vqs))
            return;
    }
    virtio_pci_modern_remove(vp);
    pci_disable_device(pdev);
    put_device(&dev->dev);
}

static void virtio_pci_shutdown(struct pci_dev *pdev)
{
    struct virtio_pci_device *vp = pci_get_drvdata(pdev);
    virtio_reset_device(&vp->vdev);
}

static const struct pci_device_id virtio_pci_id_table[] = {
    { PCI_DEVICE(PCI_VENDOR_ID_REDHAT_QUMRANET, PCI_ANY_ID) },
    { }
};
MODULE_DEVICE_TABLE(pci, virtio_pci_id_table);
static struct pci_driver virtio_pci_driver = {
    .name = "virtio-pci", .id_table = virtio_pci_id_table,
    .probe = virtio_pci_probe, .remove = virtio_pci_remove,
    .shutdown = virtio_pci_shutdown,
};
module_pci_driver(virtio_pci_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("VirtIO PCI transport");
