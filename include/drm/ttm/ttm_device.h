/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _TTM_DEVICE_H_
#define _TTM_DEVICE_H_
#include <drm/ttm/ttm_pool.h>
#include <drm/ttm/ttm_resource.h>
#include <linux/workqueue.h>
struct address_space;
struct drm_vma_offset_manager;
struct ttm_device_funcs {
    struct ttm_tt *(*ttm_tt_create)(struct ttm_buffer_object *, u32);
    int (*ttm_tt_populate)(struct ttm_device *, struct ttm_tt *, struct ttm_operation_ctx *);
    void (*ttm_tt_unpopulate)(struct ttm_device *, struct ttm_tt *);
    void (*ttm_tt_destroy)(struct ttm_device *, struct ttm_tt *);
    bool (*eviction_valuable)(struct ttm_buffer_object *, const struct ttm_place *);
    void (*evict_flags)(struct ttm_buffer_object *, struct ttm_placement *);
    int (*move)(struct ttm_buffer_object *, bool, struct ttm_operation_ctx *,
                struct ttm_resource *, struct ttm_place *);
    void (*delete_mem_notify)(struct ttm_buffer_object *);
    void (*swap_notify)(struct ttm_buffer_object *);
    int (*io_mem_reserve)(struct ttm_device *, struct ttm_resource *);
    void (*io_mem_free)(struct ttm_device *, struct ttm_resource *);
    unsigned long (*io_mem_pfn)(struct ttm_buffer_object *, unsigned long);
    int (*access_memory)(struct ttm_buffer_object *, unsigned long, void *, int, int);
    void (*release_notify)(struct ttm_buffer_object *);
};

struct ttm_device {
    struct list_head device_list;
    const struct ttm_device_funcs *funcs;
    struct ttm_resource_manager sysman;
    struct ttm_resource_manager *man_drv[TTM_NUM_MEM_TYPES];
    struct drm_vma_offset_manager *vma_manager;
    struct ttm_pool pool;
    spinlock_t lru_lock;
    struct list_head pinned;
    struct address_space *dev_mapping;
    struct workqueue_struct *wq;
};

static inline struct ttm_resource_manager *ttm_manager_type(struct ttm_device *bdev, unsigned int type)
{
    return type < TTM_NUM_MEM_TYPES ? bdev->man_drv[type] : NULL;
}
static inline void ttm_set_driver_manager(struct ttm_device *bdev, unsigned int type,
                                           struct ttm_resource_manager *man)
{
    if (type < TTM_NUM_MEM_TYPES) bdev->man_drv[type] = man;
}
int ttm_device_init(struct ttm_device *bdev, const struct ttm_device_funcs *funcs,
                    struct device *dev, struct address_space *mapping,
                    struct drm_vma_offset_manager *vma_manager, bool use_dma_alloc, bool use_dma32);
void ttm_device_fini(struct ttm_device *bdev);
#endif
