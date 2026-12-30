/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/ttm/ttm_bo.h>
#include <linux/export.h>
#include <linux/dma-fence.h>
#include <linux/mm.h>

void ttm_resource_manager_init(struct ttm_resource_manager *man, struct ttm_device *bdev, u64 size)
{
    man->bdev = bdev;
    man->size = size;
    man->usage = 0;
    man->move = NULL;
    spin_lock_init(&man->move_lock);
    for (unsigned int i = 0; i < TTM_MAX_BO_PRIORITY; ++i) INIT_LIST_HEAD(&man->lru[i]);
}
EXPORT_SYMBOL(ttm_resource_manager_init);

void ttm_resource_manager_cleanup(struct ttm_resource_manager *man)
{
    dma_fence_put(man->move);
    man->move = NULL;
}
EXPORT_SYMBOL(ttm_resource_manager_cleanup);

u64 ttm_resource_manager_usage(struct ttm_resource_manager *man)
{
    spin_lock(&man->bdev->lru_lock);
    u64 bytes = man->usage;
    spin_unlock(&man->bdev->lru_lock);
    return bytes;
}
EXPORT_SYMBOL(ttm_resource_manager_usage);

static struct list_head *resource_lru(struct ttm_resource_manager *man, struct ttm_buffer_object *bo)
{
    if (bo->pin_count) return &bo->bdev->pinned;
    unsigned int priority = bo->priority;
    if (priority >= TTM_MAX_BO_PRIORITY) priority = TTM_MAX_BO_PRIORITY - 1;
    return &man->lru[priority];
}

void ttm_resource_init(struct ttm_buffer_object *bo, const struct ttm_place *place,
                       struct ttm_resource *res)
{
    struct ttm_resource_manager *man = ttm_manager_type(bo->bdev, place->mem_type);
    res->bo = bo;
    res->size = bo->base.size;
    res->mem_type = place->mem_type;
    res->placement = place->flags;
    res->bus = (struct ttm_bus_placement){ .caching = ttm_cached };
    res->lru.type = TTM_LRU_RESOURCE;
    spin_lock(&bo->bdev->lru_lock);
    list_add_tail(&res->lru.link, resource_lru(man, bo));
    man->usage += res->size;
    spin_unlock(&bo->bdev->lru_lock);
}
EXPORT_SYMBOL(ttm_resource_init);

void ttm_resource_fini(struct ttm_resource_manager *man, struct ttm_resource *res)
{
    spin_lock(&man->bdev->lru_lock);
    list_del_init(&res->lru.link);
    man->usage -= res->size;
    res->bo = NULL;
    spin_unlock(&man->bdev->lru_lock);
}
EXPORT_SYMBOL(ttm_resource_fini);

void ttm_resource_set_bo(struct ttm_resource *res, struct ttm_buffer_object *bo)
{
    if (res->bo == bo) return;
    struct ttm_device *bdev = bo ? bo->bdev : res->bo->bdev;
    spin_lock(&bdev->lru_lock);
    res->bo = bo;
    spin_unlock(&bdev->lru_lock);
}
EXPORT_SYMBOL(ttm_resource_set_bo);

void ttm_resource_move_to_lru_tail(struct ttm_resource *res)
{
    struct ttm_buffer_object *bo = res->bo;
    if (!bo) return;
    struct ttm_resource_manager *man = ttm_manager_type(bo->bdev, res->mem_type);
    list_move_tail(&res->lru.link, resource_lru(man, bo));
}
EXPORT_SYMBOL(ttm_resource_move_to_lru_tail);

int ttm_resource_alloc(struct ttm_buffer_object *bo, const struct ttm_place *place,
                       struct ttm_resource **res)
{
    struct ttm_resource_manager *man = ttm_manager_type(bo->bdev, place->mem_type);
    *res = NULL;
    if (!ttm_resource_manager_used(man) || !man->func || !man->func->alloc) return -EINVAL;
    return man->func->alloc(man, bo, place, res);
}
EXPORT_SYMBOL(ttm_resource_alloc);

void ttm_resource_free(struct ttm_buffer_object *bo, struct ttm_resource **res)
{
    struct ttm_resource *old = *res;
    if (!old) return;
    struct ttm_resource_manager *man = ttm_manager_type(bo->bdev, old->mem_type);
    *res = NULL;
    ttm_mem_io_free(bo->bdev, old);
    man->func->free(man, old);
}
EXPORT_SYMBOL(ttm_resource_free);

bool ttm_resource_intersects(struct ttm_device *bdev, struct ttm_resource *res,
                             const struct ttm_place *place, size_t size)
{
    if (!place) return true;
    if (res->mem_type != place->mem_type) return false;
    struct ttm_resource_manager *man = ttm_manager_type(bdev, res->mem_type);
    return !man->func->intersects || man->func->intersects(man, res, place, size);
}
EXPORT_SYMBOL(ttm_resource_intersects);

bool ttm_resource_compatible(struct ttm_resource *res, struct ttm_placement *placement, bool evicting)
{
    if (res->placement & TTM_PL_FLAG_TEMPORARY) return false;
    struct ttm_resource_manager *man = ttm_manager_type(res->bo->bdev, res->mem_type);
    for (unsigned int i = 0; i < placement->num_placement; ++i) {
        const struct ttm_place *p = &placement->placement[i];
        if (p->mem_type != res->mem_type ||
            (p->flags & (evicting ? TTM_PL_FLAG_DESIRED : TTM_PL_FLAG_FALLBACK))) continue;
        if ((p->flags & TTM_PL_FLAG_CONTIGUOUS) && !(res->placement & TTM_PL_FLAG_CONTIGUOUS))
            continue;
        if (!man->func->compatible || man->func->compatible(man, res, p, res->size))
            return true;
    }
    return false;
}
EXPORT_SYMBOL(ttm_resource_compatible);
