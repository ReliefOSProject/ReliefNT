/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_VIRTIO_PCI_MODERN_H
#define _LINUX_VIRTIO_PCI_MODERN_H
#include <linux/pci.h>
#include <linux/virtio_pci.h>

struct virtio_pci_modern_device {
    struct pci_dev *pci_dev;
    struct virtio_pci_common_cfg __iomem *common;
    void __iomem *device;
    void __iomem *notify_base;
    resource_size_t notify_pa;
    u8 __iomem *isr;
    size_t notify_len, device_len, common_len;
    int notify_map_cap;
    u32 notify_offset_multiplier;
    int modern_bars;
    struct virtio_device_id id;
    int (*device_id_check)(struct pci_dev *pdev);
    u64 dma_mask;
};

/** @brief Claim the memory BARs of an enabled PCI function and map modern
 * capabilities. The caller serializes accesses to queue and feature selectors. */
int vp_modern_probe(struct virtio_pci_modern_device *mdev);
void vp_modern_remove(struct virtio_pci_modern_device *mdev);
u64 vp_modern_get_features(struct virtio_pci_modern_device *mdev);
u64 vp_modern_get_driver_features(struct virtio_pci_modern_device *mdev);
void vp_modern_set_features(struct virtio_pci_modern_device *mdev, u64 features);
u32 vp_modern_generation(struct virtio_pci_modern_device *mdev);
u8 vp_modern_get_status(struct virtio_pci_modern_device *mdev);
void vp_modern_set_status(struct virtio_pci_modern_device *mdev, u8 status);
u16 vp_modern_queue_vector(struct virtio_pci_modern_device *mdev, u16 idx, u16 vector);
u16 vp_modern_config_vector(struct virtio_pci_modern_device *mdev, u16 vector);
void vp_modern_queue_address(struct virtio_pci_modern_device *mdev, u16 idx,
                             u64 desc, u64 driver, u64 device);
void vp_modern_set_queue_enable(struct virtio_pci_modern_device *mdev, u16 idx, bool enable);
bool vp_modern_get_queue_enable(struct virtio_pci_modern_device *mdev, u16 idx);
void vp_modern_set_queue_size(struct virtio_pci_modern_device *mdev, u16 idx, u16 size);
u16 vp_modern_get_queue_size(struct virtio_pci_modern_device *mdev, u16 idx);
u16 vp_modern_get_num_queues(struct virtio_pci_modern_device *mdev);
void __iomem *vp_modern_map_vq_notify(struct virtio_pci_modern_device *mdev,
                                       u16 idx, resource_size_t *pa);
int vp_modern_get_queue_reset(struct virtio_pci_modern_device *mdev, u16 idx);
void vp_modern_set_queue_reset(struct virtio_pci_modern_device *mdev, u16 idx);
u16 vp_modern_avq_num(struct virtio_pci_modern_device *mdev);
u16 vp_modern_avq_index(struct virtio_pci_modern_device *mdev);
#endif
