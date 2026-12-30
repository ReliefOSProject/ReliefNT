/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/dma-fence.h>
#include <linux/module.h>
#include <linux/slab.h>

struct virtio_gpu_fence {
    struct dma_fence base;
    spinlock_t lock;
};

static const char *virtio_gpu_fence_driver_name(struct dma_fence *f)
{
    (void)f;
    return "virtio_gpu";
}

static const char *virtio_gpu_fence_timeline_name(struct dma_fence *f)
{
    (void)f;
    return "virtio_gpu";
}

static void virtio_gpu_dma_fence_release(struct dma_fence *f)
{
    kfree(container_of(f, struct virtio_gpu_fence, base));
    module_put(THIS_MODULE);
}

static const struct dma_fence_ops virtio_gpu_fence_ops = {
    .use_64bit_seqno = true,
    .get_driver_name = virtio_gpu_fence_driver_name,
    .get_timeline_name = virtio_gpu_fence_timeline_name,
    .release = virtio_gpu_dma_fence_release,
};

/** @brief A sync_file may outlive both the submitting file and the last device handle. */
struct dma_fence *virtio_gpu_fence_create(u64 context, u64 seqno)
{
    struct virtio_gpu_fence *fence = kzalloc(sizeof(*fence), GFP_KERNEL);
    if (!fence) return NULL;
    if (!try_module_get(THIS_MODULE)) {
        kfree(fence);
        return NULL;
    }
    spin_lock_init(&fence->lock);
    dma_fence_init(&fence->base, &virtio_gpu_fence_ops, &fence->lock, context, seqno);
    return &fence->base;
}
