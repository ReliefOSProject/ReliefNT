/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _TTM_BO_H_
#define _TTM_BO_H_
#include <drm/drm_gem.h>
#include <drm/ttm/ttm_device.h>
#include <linux/errno.h>
#include <linux/kref.h>
#include <linux/iosys-map.h>
#include <linux/mm.h>
#include <linux/pfn.h>
#define TTM_BO_VM_NUM_PREFAULT 16
enum ttm_bo_type { ttm_bo_type_device, ttm_bo_type_kernel, ttm_bo_type_sg };

struct ttm_buffer_object {
    struct drm_gem_object base;
    struct ttm_device *bdev;
    enum ttm_bo_type type;
    u32 page_alignment;
    void (*destroy)(struct ttm_buffer_object *bo);
    struct kref kref;
    struct ttm_resource *resource;
    struct ttm_tt *ttm;
    bool deleted;
    struct ttm_lru_bulk_move *bulk_move;
    unsigned int priority, pin_count;
    struct work_struct delayed_delete;
    struct sg_table *sg;
};

struct ttm_operation_ctx {
    bool interruptible, no_wait_gpu, gfp_retry_mayfail, allow_res_evict, force_alloc;
    struct dma_resv *resv;
    u64 bytes_moved;
};

static inline struct ttm_buffer_object *ttm_bo_get(struct ttm_buffer_object *bo)
{
    kref_get(&bo->kref);
    return bo;
}
static inline struct ttm_buffer_object *ttm_bo_get_unless_zero(struct ttm_buffer_object *bo)
{
    return bo && kref_get_unless_zero(&bo->kref) ? bo : NULL;
}
static inline int ttm_bo_reserve(struct ttm_buffer_object *bo, bool interruptible,
                                 bool no_wait, struct ww_acquire_ctx *ticket)
{
    if (no_wait) return dma_resv_trylock(bo->base.resv) ? 0 : -EBUSY;
    return interruptible ? dma_resv_lock_interruptible(bo->base.resv, ticket) :
                           dma_resv_lock(bo->base.resv, ticket);
}
void ttm_bo_move_to_lru_tail(struct ttm_buffer_object *bo);
static inline void ttm_bo_move_to_lru_tail_unlocked(struct ttm_buffer_object *bo)
{
    spin_lock(&bo->bdev->lru_lock);
    ttm_bo_move_to_lru_tail(bo);
    spin_unlock(&bo->bdev->lru_lock);
}
static inline void ttm_bo_unreserve(struct ttm_buffer_object *bo)
{
    ttm_bo_move_to_lru_tail_unlocked(bo);
    dma_resv_unlock(bo->base.resv);
}
static inline void ttm_bo_assign_mem(struct ttm_buffer_object *bo, struct ttm_resource *res)
{
    bo->resource = res;
    if (res) ttm_resource_set_bo(res, bo);
}
static inline void ttm_bo_move_null(struct ttm_buffer_object *bo, struct ttm_resource *res)
{
    ttm_resource_free(bo, &bo->resource);
    ttm_bo_assign_mem(bo, res);
}

int ttm_bo_init_reserved(struct ttm_device *bdev, struct ttm_buffer_object *bo,
                         enum ttm_bo_type type, struct ttm_placement *placement, u32 alignment,
                         struct ttm_operation_ctx *ctx, struct sg_table *sg, struct dma_resv *resv,
                         void (*destroy)(struct ttm_buffer_object *));
int ttm_bo_init_validate(struct ttm_device *bdev, struct ttm_buffer_object *bo,
                         enum ttm_bo_type type, struct ttm_placement *placement, u32 alignment,
                         bool interruptible, struct sg_table *sg, struct dma_resv *resv,
                         void (*destroy)(struct ttm_buffer_object *));
void ttm_bo_put(struct ttm_buffer_object *bo);
void ttm_bo_pin(struct ttm_buffer_object *bo);
void ttm_bo_unpin(struct ttm_buffer_object *bo);
int ttm_bo_validate(struct ttm_buffer_object *bo, struct ttm_placement *placement,
                    struct ttm_operation_ctx *ctx);
bool ttm_bo_eviction_valuable(struct ttm_buffer_object *bo, const struct ttm_place *place);
int ttm_bo_wait_ctx(struct ttm_buffer_object *bo, struct ttm_operation_ctx *ctx);
int ttm_bo_move_memcpy(struct ttm_buffer_object *bo, struct ttm_operation_ctx *ctx,
                       struct ttm_resource *new_mem);
void ttm_bo_unmap_virtual(struct ttm_buffer_object *bo);
int ttm_mem_io_reserve(struct ttm_device *bdev, struct ttm_resource *mem);
void ttm_mem_io_free(struct ttm_device *bdev, struct ttm_resource *mem);
int ttm_bo_vmap(struct ttm_buffer_object *bo, struct iosys_map *map);
void ttm_bo_vunmap(struct ttm_buffer_object *bo, struct iosys_map *map);
vm_fault_t ttm_bo_vm_reserve(struct ttm_buffer_object *bo, struct vm_fault *vmf);
vm_fault_t ttm_bo_vm_fault_reserved(struct vm_fault *vmf, pgprot_t prot, pgoff_t num_prefault);
vm_fault_t ttm_bo_vm_fault(struct vm_fault *vmf);
void ttm_bo_vm_open(struct vm_area_struct *vma);
void ttm_bo_vm_close(struct vm_area_struct *vma);
int ttm_bo_mmap_obj(struct vm_area_struct *vma, struct ttm_buffer_object *bo);
#endif
