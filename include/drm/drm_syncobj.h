/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_SYNCOBJ_H
#define RELIEFNT_DRM_SYNCOBJ_H
#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>

struct drm_file;
struct drm_syncobj {
    struct kref refcount;
    struct dma_fence *fence;
    struct list_head cb_list;
    struct list_head ev_fd_list;
    spinlock_t lock;
};

void drm_syncobj_free(struct kref *ref);
static inline void drm_syncobj_get(struct drm_syncobj *obj)
{
    kref_get(&obj->refcount);
}
static inline void drm_syncobj_put(struct drm_syncobj *obj)
{
    kref_put(&obj->refcount, drm_syncobj_free);
}
static inline struct dma_fence *drm_syncobj_fence_get(struct drm_syncobj *obj)
{
    unsigned long flags;
    spin_lock_irqsave(&obj->lock, flags);
    struct dma_fence *fence = dma_fence_get(obj->fence);
    spin_unlock_irqrestore(&obj->lock, flags);
    return fence;
}
int drm_syncobj_create(struct drm_syncobj **out, uint32_t flags, struct dma_fence *fence);
struct drm_syncobj *drm_syncobj_find(struct drm_file *file, u32 handle);
int drm_syncobj_get_handle(struct drm_file *file, struct drm_syncobj *obj, u32 *handle);
int drm_syncobj_get_fd(struct drm_syncobj *obj, int *fd);
void drm_syncobj_replace_fence(struct drm_syncobj *obj, struct dma_fence *fence);
void drm_syncobj_add_point(struct drm_syncobj *obj, struct dma_fence_chain *chain,
                           struct dma_fence *fence, u64 point);
int drm_syncobj_find_fence(struct drm_file *file, u32 handle, u64 point, u64 flags,
                           struct dma_fence **fence);
#endif
