/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _TTM_RANGE_MANAGER_H_
#define _TTM_RANGE_MANAGER_H_
#include <drm/drm_mm.h>
#include <drm/ttm/ttm_device.h>
struct ttm_range_mgr_node {
    struct ttm_resource base;
    struct drm_mm_node mm_nodes[];
};
static inline struct ttm_range_mgr_node *to_ttm_range_mgr_node(struct ttm_resource *res)
{
    return container_of(res, struct ttm_range_mgr_node, base);
}
int ttm_range_man_init_nocheck(struct ttm_device *bdev, unsigned int type, bool use_tt,
                               unsigned long p_size);
int ttm_range_man_fini_nocheck(struct ttm_device *bdev, unsigned int type);
static inline int ttm_range_man_init(struct ttm_device *bdev, unsigned int type, bool use_tt,
                                      unsigned long p_size)
{
    return ttm_range_man_init_nocheck(bdev, type, use_tt, p_size);
}
static inline int ttm_range_man_fini(struct ttm_device *bdev, unsigned int type)
{
    return ttm_range_man_fini_nocheck(bdev, type);
}
#endif
