/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/ttm/ttm_bo.h>
#include <linux/export.h>
#include <drm/ttm/ttm_tt.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/slab.h>

/** @brief Wait for all operations, including bookkeeping fences, before reusing storage. */
int ttm_bo_wait_ctx(struct ttm_buffer_object *bo, struct ttm_operation_ctx *ctx)
{
    if (ctx->no_wait_gpu)
        return dma_resv_test_signaled(bo->base.resv, DMA_RESV_USAGE_BOOKKEEP) ? 0 : -EBUSY;
    long rc = dma_resv_wait_timeout(bo->base.resv, DMA_RESV_USAGE_BOOKKEEP,
                                    ctx->interruptible, 15 * HZ);
    return rc > 0 ? 0 : rc < 0 ? (int)rc : -EBUSY;
}
EXPORT_SYMBOL(ttm_bo_wait_ctx);

void ttm_bo_unmap_virtual(struct ttm_buffer_object *bo)
{
    if (drm_vma_node_size(&bo->base.vma_node))
        unmap_mapping_range(bo->bdev->dev_mapping,
                            drm_vma_node_offset_addr(&bo->base.vma_node), bo->base.size, 1);
    if (bo->resource) ttm_mem_io_free(bo->bdev, bo->resource);
}
EXPORT_SYMBOL(ttm_bo_unmap_virtual);

static void release_memory(struct ttm_buffer_object *bo)
{
    if (bo->bdev->funcs->delete_mem_notify) bo->bdev->funcs->delete_mem_notify(bo);
    ttm_tt_destroy(bo->bdev, bo->ttm);
    bo->ttm = NULL;
    ttm_resource_free(bo, &bo->resource);
    if (bo->destroy) bo->destroy(bo);
    else {
        drm_gem_object_release(&bo->base);
        kfree(bo);
    }
}

static void delete_work(struct work_struct *work)
{
    struct ttm_buffer_object *bo = container_of(work, struct ttm_buffer_object, delayed_delete);
    dma_resv_wait_timeout(bo->base.resv, DMA_RESV_USAGE_BOOKKEEP, false, MAX_SCHEDULE_TIMEOUT);
    release_memory(bo);
}

static void release_bo(struct kref *ref)
{
    struct ttm_buffer_object *bo = container_of(ref, struct ttm_buffer_object, kref);
    if (bo->bdev->funcs->release_notify) bo->bdev->funcs->release_notify(bo);
    drm_vma_offset_remove(bo->bdev->vma_manager, &bo->base.vma_node);
    if (!dma_resv_test_signaled(bo->base.resv, DMA_RESV_USAGE_BOOKKEEP)) {
        bo->deleted = true;
        INIT_WORK(&bo->delayed_delete, delete_work);
        if (queue_work(bo->bdev->wq, &bo->delayed_delete)) return;
        delete_work(&bo->delayed_delete);
        return;
    }
    release_memory(bo);
}

void ttm_bo_put(struct ttm_buffer_object *bo)
{
    if (bo) kref_put(&bo->kref, release_bo);
}
EXPORT_SYMBOL(ttm_bo_put);

/** @brief Move a reserved object under the device LRU lock. */
void ttm_bo_move_to_lru_tail(struct ttm_buffer_object *bo)
{
    if (bo->resource) ttm_resource_move_to_lru_tail(bo->resource);
}
EXPORT_SYMBOL(ttm_bo_move_to_lru_tail);

void ttm_bo_pin(struct ttm_buffer_object *bo)
{
    spin_lock(&bo->bdev->lru_lock);
    if (!bo->pin_count++) ttm_bo_move_to_lru_tail(bo);
    spin_unlock(&bo->bdev->lru_lock);
}
EXPORT_SYMBOL(ttm_bo_pin);

void ttm_bo_unpin(struct ttm_buffer_object *bo)
{
    spin_lock(&bo->bdev->lru_lock);
    if (bo->pin_count && !--bo->pin_count) ttm_bo_move_to_lru_tail(bo);
    spin_unlock(&bo->bdev->lru_lock);
}
EXPORT_SYMBOL(ttm_bo_unpin);

bool ttm_bo_eviction_valuable(struct ttm_buffer_object *bo, const struct ttm_place *place)
{
    return bo->resource && ttm_resource_intersects(bo->bdev, bo->resource, place, bo->base.size);
}
EXPORT_SYMBOL(ttm_bo_eviction_valuable);

static int move_resource(struct ttm_buffer_object *bo, struct ttm_resource *dest,
                         struct ttm_operation_ctx *ctx, bool evict, struct ttm_place *hop)
{
    struct ttm_device *bdev = bo->bdev;
    bool from_tt = !bo->resource || ttm_manager_type(bdev, bo->resource->mem_type)->use_tt;
    int ret;
    if (bo->resource) ttm_bo_unmap_virtual(bo);
    if (ttm_manager_type(bdev, dest->mem_type)->use_tt) {
        ret = ttm_tt_create(bo, from_tt);
        if (ret) return ret;
        if (dest->mem_type != TTM_PL_SYSTEM) {
            ret = ttm_tt_populate(bdev, bo->ttm, ctx);
            if (ret) goto fail;
        }
    }
    ret = dma_resv_reserve_fences(bo->base.resv, 1);
    if (!ret) {
        ret = bdev->funcs->move ? bdev->funcs->move(bo, evict, ctx, dest, hop) :
                                  ttm_bo_move_memcpy(bo, ctx, dest);
        if (!ret) ctx->bytes_moved += bo->base.size;
    }
fail:
    if (ret && ret != -EMULTIHOP && !from_tt) {
        ttm_tt_destroy(bdev, bo->ttm);
        bo->ttm = NULL;
    }
    return ret;
}

/* The LRU does not hold a reference. Lock candidates without blocking and
 * acquire a reference before leaving the list lock. */
static struct ttm_buffer_object *take_victim(struct ttm_resource_manager *man,
                                             const struct ttm_place *place,
                                             struct ttm_buffer_object *requester,
                                             struct ttm_operation_ctx *ctx)
{
    struct ttm_device *bdev = man->bdev;
    spin_lock(&bdev->lru_lock);
    for (unsigned int i = 0; i < TTM_MAX_BO_PRIORITY; ++i) {
        struct ttm_lru_item *item;
        list_for_each_entry(item, &man->lru[i], link) {
            if (item->type != TTM_LRU_RESOURCE) continue;
            struct ttm_resource *res = container_of(item, struct ttm_resource, lru);
            struct ttm_buffer_object *bo = res->bo;
            if (!bo || bo == requester || bo->resource != res || bo->pin_count) continue;
            struct dma_resv *r = bo->base.resv;
            if (!dma_resv_trylock(r)) continue;
            bool ok = !place || (bdev->funcs->eviction_valuable ?
                      bdev->funcs->eviction_valuable(bo, place) :
                      ttm_bo_eviction_valuable(bo, place));
            if (ok && (!ctx->no_wait_gpu || dma_resv_test_signaled(r, DMA_RESV_USAGE_BOOKKEEP))
                && ttm_bo_get_unless_zero(bo)) {
                spin_unlock(&bdev->lru_lock);
                return bo;
            }
            dma_resv_unlock(r);
        }
    }
    spin_unlock(&bdev->lru_lock);
    return NULL;
}

static int validate_placement(struct ttm_buffer_object *, struct ttm_placement *,
                              struct ttm_operation_ctx *, bool);

static int evict_one(struct ttm_resource_manager *man, const struct ttm_place *place,
                     struct ttm_buffer_object *requester, struct ttm_operation_ctx *ctx)
{
    struct ttm_buffer_object *bo = take_victim(man, place, requester, ctx);
    if (!bo) return -ENOSPC;
    const struct ttm_place system = { .mem_type = TTM_PL_SYSTEM };
    struct ttm_placement choices = { .placement = &system, .num_placement = 1 };
    if (man->bdev->funcs->evict_flags) {
        choices = (struct ttm_placement){0};
        man->bdev->funcs->evict_flags(bo, &choices);
    }
    int ret = validate_placement(bo, &choices, ctx, true);
    if (!ret && bo->resource && ttm_manager_type(bo->bdev, bo->resource->mem_type) == man)
        ret = -ENOSPC;
    ttm_bo_unreserve(bo);
    ttm_bo_put(bo);
    return ret;
}

int ttm_resource_manager_evict_all(struct ttm_device *bdev, struct ttm_resource_manager *man)
{
    if (!man || man->bdev != bdev) return -EINVAL;
    struct ttm_operation_ctx ctx = {0};
    while (ttm_resource_manager_usage(man)) {
        int rc = evict_one(man, NULL, NULL, &ctx);
        if (rc) return rc == -ENOSPC ? -EBUSY : rc;
    }
    return 0;
}
EXPORT_SYMBOL(ttm_resource_manager_evict_all);

static int allocate_place(struct ttm_buffer_object *bo, const struct ttm_place *place,
                          struct ttm_operation_ctx *ctx, struct ttm_resource **target,
                          bool force)
{
    struct ttm_resource_manager *man = ttm_manager_type(bo->bdev, place->mem_type);
    if (!ttm_resource_manager_used(man)) return -ENOSPC;
    int ret = ttm_resource_alloc(bo, place, target);
    if (!force || ret != -ENOSPC) return ret;
    u64 limit = ttm_resource_manager_usage(man) >> PAGE_SHIFT;
    while (ret == -ENOSPC && limit--) {
        ret = evict_one(man, place, bo, ctx);
        if (ret) break;
        ret = ttm_resource_alloc(bo, place, target);
    }
    return ret;
}

static int validate_placement(struct ttm_buffer_object *bo, struct ttm_placement *choices,
                              struct ttm_operation_ctx *ctx, bool evict)
{
    if (!choices->num_placement) {
        if (bo->pin_count) return -EINVAL;
        int rc = ttm_bo_wait_ctx(bo, ctx);
        if (rc) return rc;
        ttm_bo_unmap_virtual(bo);
        ttm_resource_free(bo, &bo->resource);
        ttm_tt_destroy(bo->bdev, bo->ttm);
        bo->ttm = NULL;
        return ttm_tt_create(bo, true);
    }
    for (unsigned int pass = 0; pass < 2; ++pass) {
        if (bo->resource && ttm_resource_compatible(bo->resource, choices, pass)) return 0;
        if (bo->pin_count) return -EINVAL;
        for (unsigned int i = 0; i < choices->num_placement; ++i) {
            const struct ttm_place *p = &choices->placement[i];
            if (p->flags & (pass ? TTM_PL_FLAG_DESIRED : TTM_PL_FLAG_FALLBACK)) continue;
            struct ttm_resource *res = NULL;
            int ret = allocate_place(bo, p, ctx, &res, pass && !evict);
            if (ret == -ENOSPC) continue;
            if (ret) return ret;
            struct ttm_place hop = {0};
            ret = move_resource(bo, res, ctx, evict, &hop);
            if (ret == -EMULTIHOP) {
                struct ttm_resource *tmp = NULL;
                hop.flags |= TTM_PL_FLAG_TEMPORARY;
                ret = allocate_place(bo, &hop, ctx, &tmp, !evict);
                if (!ret) {
                    ret = move_resource(bo, tmp, ctx, false, NULL);
                    if (ret) ttm_resource_free(bo, &tmp);
                    else ret = move_resource(bo, res, ctx, evict, &hop);
                }
            }
            if (ret) ttm_resource_free(bo, &res);
            return ret;
        }
    }
    return -ENOMEM;
}

/** @brief Validate the reserved BO against preferred and fallback placements. */
int ttm_bo_validate(struct ttm_buffer_object *bo, struct ttm_placement *placement,
                    struct ttm_operation_ctx *ctx)
{
    return validate_placement(bo, placement, ctx, false);
}
EXPORT_SYMBOL(ttm_bo_validate);

int ttm_bo_init_reserved(struct ttm_device *bdev, struct ttm_buffer_object *bo,
                         enum ttm_bo_type type, struct ttm_placement *placement, u32 alignment,
                         struct ttm_operation_ctx *ctx, struct sg_table *sg, struct dma_resv *resv,
                         void (*destroy)(struct ttm_buffer_object *))
{
    kref_init(&bo->kref);
    bo->bdev = bdev;
    bo->type = type;
    bo->page_alignment = alignment;
    bo->destroy = destroy;
    bo->pin_count = 0;
    bo->sg = sg;
    bo->base.resv = resv ? resv : &bo->base._resv;
    int ret = 0;
    if (type != ttm_bo_type_kernel)
        ret = drm_vma_offset_add(bdev->vma_manager, &bo->base.vma_node, PFN_UP(bo->base.size));
    if (!ret && !resv) ret = dma_resv_lock(bo->base.resv, NULL);
    if (!ret) {
        ret = ttm_bo_validate(bo, placement, ctx);
        if (ret && !resv) dma_resv_unlock(bo->base.resv);
    }
    if (ret) ttm_bo_put(bo);
    return ret;
}
EXPORT_SYMBOL(ttm_bo_init_reserved);

int ttm_bo_init_validate(struct ttm_device *bdev, struct ttm_buffer_object *bo,
                         enum ttm_bo_type type, struct ttm_placement *placement, u32 alignment,
                         bool interruptible, struct sg_table *sg, struct dma_resv *resv,
                         void (*destroy)(struct ttm_buffer_object *))
{
    struct ttm_operation_ctx ctx = { .interruptible = interruptible };
    int ret = ttm_bo_init_reserved(bdev, bo, type, placement, alignment, &ctx, sg, resv, destroy);
    if (!ret && !resv) ttm_bo_unreserve(bo);
    return ret;
}
EXPORT_SYMBOL(ttm_bo_init_validate);
