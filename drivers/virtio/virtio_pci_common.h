/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VIRTIO_PCI_COMMON_H
#define VIRTIO_PCI_COMMON_H
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <linux/virtio_pci_modern.h>

struct virtio_pci_vq_info {
    struct virtqueue *vq;
    struct list_head node;
    unsigned int msix_vector;
};

enum { VP_MSIX_CONFIG_VECTOR, VP_MSIX_VQ_VECTOR };

struct virtio_pci_device {
    struct virtio_device vdev;
    struct pci_dev *pci_dev;
    struct virtio_pci_modern_device mdev;
    u8 __iomem *isr;
    spinlock_t lock;
    struct list_head virtqueues, slow_virtqueues;
    struct virtio_pci_vq_info **vqs;
    int msix_enabled, intx_enabled;
    cpumask_var_t *msix_affinity_masks;
    char (*msix_names)[256];
    unsigned int msix_vectors, msix_used_vectors;
    bool per_vq_vectors;
};

static inline struct virtio_pci_device *to_vp_device(struct virtio_device *vdev)
{
    return container_of(vdev, struct virtio_pci_device, vdev);
}

int virtio_pci_modern_probe(struct virtio_pci_device *vp);
void virtio_pci_modern_remove(struct virtio_pci_device *vp);
int vp_find_vqs(struct virtio_device *dev, unsigned int nvqs, struct virtqueue *vqs[],
                struct virtqueue_info info[], struct irq_affinity *desc);
void vp_del_vqs(struct virtio_device *dev);
int vp_set_vq_affinity(struct virtqueue *vq, const struct cpumask *mask);
const struct cpumask *vp_get_vq_affinity(struct virtio_device *vdev, int index);
void vp_synchronize_vectors(struct virtio_device *dev);
const char *vp_bus_name(struct virtio_device *dev);
struct virtqueue *vp_setup_vq(struct virtio_pci_device *vp, unsigned int index,
                              struct virtqueue_info *info);
#endif
