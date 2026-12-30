/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _KERNEL_VIRTIO_RING_H
#define _KERNEL_VIRTIO_RING_H
#include <asm/barrier.h>
#include <linux/interrupt.h>
#include <linux/virtio.h>
#include <uapi/linux/virtio_ring.h>

static inline void virtio_mb(bool weak)
{
    if (weak)
        dma_mb();
    else
        mb();
}
static inline void virtio_rmb(bool weak)
{
    if (weak)
        dma_rmb();
    else
        rmb();
}
static inline void virtio_wmb(bool weak)
{
    if (weak)
        dma_wmb();
    else
        wmb();
}
#define virtio_store_mb(weak, ptr, val) do { WRITE_ONCE(*(ptr), (val)); virtio_mb(weak); } while (0)

struct virtqueue *vring_create_virtqueue(unsigned int index, unsigned int num,
                                         unsigned int align, struct virtio_device *vdev,
                                         bool weak, bool reduce, bool ctx,
                                         bool (*notify)(struct virtqueue *),
                                         void (*callback)(struct virtqueue *), const char *name);
struct virtqueue *vring_create_virtqueue_dma(unsigned int index, unsigned int num,
                                             unsigned int align, struct virtio_device *vdev,
                                             bool weak, bool reduce, bool ctx,
                                             bool (*notify)(struct virtqueue *),
                                             void (*callback)(struct virtqueue *),
                                             const char *name, struct device *dma_dev);
struct virtqueue *vring_new_virtqueue(unsigned int index, unsigned int num, unsigned int align,
                                      struct virtio_device *vdev, bool weak, bool ctx, void *pages,
                                      bool (*notify)(struct virtqueue *),
                                      void (*callback)(struct virtqueue *), const char *name);
void vring_del_virtqueue(struct virtqueue *vq);
void vring_transport_features(struct virtio_device *dev);
irqreturn_t vring_interrupt(int irq, void *vq);
u32 vring_notification_data(struct virtqueue *vq);
void __virtqueue_break(struct virtqueue *vq);
void __virtqueue_unbreak(struct virtqueue *vq);
#endif
