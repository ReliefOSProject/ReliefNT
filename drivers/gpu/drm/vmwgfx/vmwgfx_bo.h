/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _VMWGFX_BO_H_
#define _VMWGFX_BO_H_
#include <drm/drm_gem.h>
#include <linux/dma-mapping.h>

struct vmw_bo {
    struct drm_gem_object base;
    void *vaddr;
    dma_addr_t dma_addr;
    u64 write_epoch;
    bool is_dumb;
    bool exposed, writable;
};

static inline struct vmw_bo *gem_to_vmw_bo(const struct drm_gem_object *obj)
{
    return container_of(obj, struct vmw_bo, base);
}
int vmw_bo_create(struct drm_device *dev, size_t size, struct drm_gem_object **out);
int vmw_bo_create_handle(struct drm_file *file, size_t size, bool dumb, u32 *handle, u64 *offset);
void vmw_bo_unmap(struct vmw_bo *bo);
#endif
