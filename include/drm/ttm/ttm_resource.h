/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _TTM_RESOURCE_H_
#define _TTM_RESOURCE_H_
#include <drm/ttm/ttm_caching.h>
#include <drm/ttm/ttm_placement.h>
#include <linux/list.h>
#include <linux/spinlock.h>

#define TTM_MAX_BO_PRIORITY 4U
#define TTM_NUM_MEM_TYPES 8
struct ttm_device;
struct ttm_buffer_object;
struct ttm_resource;
struct ttm_resource_manager;
struct drm_printer;
struct dma_fence;

enum ttm_lru_item_type { TTM_LRU_RESOURCE, TTM_LRU_HITCH };
struct ttm_lru_item {
    struct list_head link;
    enum ttm_lru_item_type type;
};

struct ttm_resource_manager_func {
    int (*alloc)(struct ttm_resource_manager *, struct ttm_buffer_object *,
                 const struct ttm_place *, struct ttm_resource **);
    void (*free)(struct ttm_resource_manager *, struct ttm_resource *);
    bool (*intersects)(struct ttm_resource_manager *, struct ttm_resource *,
                       const struct ttm_place *, size_t);
    bool (*compatible)(struct ttm_resource_manager *, struct ttm_resource *,
                       const struct ttm_place *, size_t);
    void (*debug)(struct ttm_resource_manager *, struct drm_printer *);
};

struct ttm_resource_manager {
    bool use_type, use_tt;
    struct ttm_device *bdev;
    u64 size;
    const struct ttm_resource_manager_func *func;
    spinlock_t move_lock;
    struct dma_fence *move;
    struct list_head lru[TTM_MAX_BO_PRIORITY];
    u64 usage;
};

struct ttm_bus_placement {
    void *addr;
    phys_addr_t offset;
    bool is_iomem;
    enum ttm_caching caching;
};

/** @brief A placement in a memory manager. Start is in pages and size is in bytes. */
struct ttm_resource {
    unsigned long start;
    size_t size;
    u32 mem_type, placement;
    struct ttm_bus_placement bus;
    struct ttm_buffer_object *bo;
    struct ttm_lru_item lru;
};

static inline bool ttm_resource_manager_used(struct ttm_resource_manager *man)
{
    return man && man->use_type;
}
static inline void ttm_resource_manager_set_used(struct ttm_resource_manager *man, bool used)
{
    man->use_type = used;
}
static inline bool ttm_resource_manager_use_tt(struct ttm_resource_manager *man)
{
    return man->use_tt;
}
void ttm_resource_manager_init(struct ttm_resource_manager *man, struct ttm_device *bdev, u64 size);
void ttm_resource_manager_cleanup(struct ttm_resource_manager *man);
int ttm_resource_manager_evict_all(struct ttm_device *bdev, struct ttm_resource_manager *man);
u64 ttm_resource_manager_usage(struct ttm_resource_manager *man);
void ttm_resource_init(struct ttm_buffer_object *bo, const struct ttm_place *place,
                       struct ttm_resource *res);
void ttm_resource_fini(struct ttm_resource_manager *man, struct ttm_resource *res);
int ttm_resource_alloc(struct ttm_buffer_object *bo, const struct ttm_place *place,
                       struct ttm_resource **res);
void ttm_resource_free(struct ttm_buffer_object *bo, struct ttm_resource **res);
void ttm_resource_move_to_lru_tail(struct ttm_resource *res);
bool ttm_resource_compatible(struct ttm_resource *res, struct ttm_placement *placement,
                             bool evicting);
void ttm_resource_set_bo(struct ttm_resource *res, struct ttm_buffer_object *bo);
bool ttm_resource_intersects(struct ttm_device *bdev, struct ttm_resource *res,
                             const struct ttm_place *place, size_t size);
#endif
