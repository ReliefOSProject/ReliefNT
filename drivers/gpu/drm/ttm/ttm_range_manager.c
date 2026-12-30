/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/ttm/ttm_bo.h>
#include <linux/export.h>
#include <drm/ttm/ttm_range_manager.h>
#include <linux/mm.h>
#include <linux/slab.h>

struct ttm_range_manager {
    struct ttm_resource_manager manager;
    struct drm_mm mm;
    spinlock_t lock;
};

static struct ttm_range_manager *to_range(struct ttm_resource_manager *man)
{
    return container_of(man, struct ttm_range_manager, manager);
}

static int ttm_range_man_alloc(struct ttm_resource_manager *man, struct ttm_buffer_object *bo,
                               const struct ttm_place *place, struct ttm_resource **out)
{
    struct ttm_range_manager *range = to_range(man);
    u64 last = place->lpfn && place->lpfn < man->size ? place->lpfn : man->size;
    u64 pages = (bo->base.size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    if (last <= place->fpfn || pages > last - place->fpfn) return -ENOSPC;
    struct ttm_range_mgr_node *node = kzalloc(sizeof(*node) + sizeof(node->mm_nodes[0]), GFP_KERNEL);
    if (!node) return -ENOMEM;
    enum drm_mm_insert_mode mode = (place->flags & TTM_PL_FLAG_TOPDOWN) ?
                                    DRM_MM_INSERT_HIGH : DRM_MM_INSERT_BEST;
    spin_lock(&range->lock);
    int ret = drm_mm_insert_node_in_range(&range->mm, node->mm_nodes, pages,
        bo->page_alignment, 0, place->fpfn, last, mode);
    spin_unlock(&range->lock);
    if (ret) {
        kfree(node);
        return ret;
    }
    ttm_resource_init(bo, place, &node->base);
    node->base.start = node->mm_nodes[0].start;
    node->base.placement |= TTM_PL_FLAG_CONTIGUOUS;
    *out = &node->base;
    return 0;
}

static void ttm_range_man_free(struct ttm_resource_manager *man, struct ttm_resource *res)
{
    struct ttm_range_manager *range = to_range(man);
    struct ttm_range_mgr_node *node = to_ttm_range_mgr_node(res);
    ttm_resource_fini(man, res);
    spin_lock(&range->lock);
    drm_mm_remove_node(node->mm_nodes);
    spin_unlock(&range->lock);
    kfree(node);
}

static bool ttm_range_man_intersects(struct ttm_resource_manager *man, struct ttm_resource *res,
                                     const struct ttm_place *place, size_t size)
{
    (void)man;
    (void)size;
    u64 end = res->start + to_ttm_range_mgr_node(res)->mm_nodes[0].size;
    return end > place->fpfn && (!place->lpfn || res->start < place->lpfn);
}

static bool ttm_range_man_compatible(struct ttm_resource_manager *man, struct ttm_resource *res,
                                     const struct ttm_place *place, size_t size)
{
    (void)man;
    (void)size;
    u64 end = res->start + to_ttm_range_mgr_node(res)->mm_nodes[0].size;
    return res->start >= place->fpfn && (!place->lpfn || end <= place->lpfn);
}

static const struct ttm_resource_manager_func range_funcs = {
    .alloc = ttm_range_man_alloc, .free = ttm_range_man_free,
    .intersects = ttm_range_man_intersects, .compatible = ttm_range_man_compatible,
};

int ttm_range_man_init_nocheck(struct ttm_device *bdev, unsigned int type, bool use_tt,
                               unsigned long pages)
{
    if (!pages || type >= TTM_NUM_MEM_TYPES || ttm_manager_type(bdev, type)) return -EINVAL;
    struct ttm_range_manager *range = kzalloc(sizeof(*range), GFP_KERNEL);
    if (!range) return -ENOMEM;
    spin_lock_init(&range->lock);
    drm_mm_init(&range->mm, 0, pages);
    ttm_resource_manager_init(&range->manager, bdev, pages);
    range->manager.use_tt = use_tt;
    range->manager.func = &range_funcs;
    ttm_set_driver_manager(bdev, type, &range->manager);
    ttm_resource_manager_set_used(&range->manager, true);
    return 0;
}
EXPORT_SYMBOL(ttm_range_man_init_nocheck);

int ttm_range_man_fini_nocheck(struct ttm_device *bdev, unsigned int type)
{
    struct ttm_resource_manager *man = ttm_manager_type(bdev, type);
    if (!man) return 0;
    if (man->func != &range_funcs) return -EINVAL;
    struct ttm_range_manager *range = to_range(man);
    ttm_resource_manager_set_used(man, false);
    int ret = ttm_resource_manager_evict_all(bdev, man);
    if (ret || !drm_mm_clean(&range->mm)) {
        ttm_resource_manager_set_used(man, true);
        return ret ? ret : -EBUSY;
    }
    ttm_set_driver_manager(bdev, type, NULL);
    drm_mm_takedown(&range->mm);
    ttm_resource_manager_cleanup(man);
    kfree(range);
    return 0;
}
EXPORT_SYMBOL(ttm_range_man_fini_nocheck);
