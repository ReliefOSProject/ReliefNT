/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _TTM_TT_H_
#define _TTM_TT_H_
#include <drm/ttm/ttm_device.h>
#define TTM_TT_FLAG_SWAPPED (1U << 0)
#define TTM_TT_FLAG_ZERO_ALLOC (1U << 1)
#define TTM_TT_FLAG_EXTERNAL (1U << 2)
#define TTM_TT_FLAG_EXTERNAL_MAPPABLE (1U << 3)
#define TTM_TT_FLAG_DECRYPTED (1U << 4)
#define TTM_TT_FLAG_PRIV_POPULATED (1U << 5)
struct ttm_tt {
    struct page **pages;
    u32 page_flags, num_pages;
    struct sg_table *sg;
    dma_addr_t *dma_address;
    struct file *swap_storage;
    enum ttm_caching caching;
};
static inline bool ttm_tt_is_populated(struct ttm_tt *tt)
{
    return tt && (tt->page_flags & TTM_TT_FLAG_PRIV_POPULATED);
}
int ttm_tt_create(struct ttm_buffer_object *bo, bool zero_alloc);
int ttm_tt_init(struct ttm_tt *tt, struct ttm_buffer_object *bo, u32 flags,
                enum ttm_caching caching, unsigned long extra_pages);
int ttm_sg_tt_init(struct ttm_tt *tt, struct ttm_buffer_object *bo, u32 flags,
                   enum ttm_caching caching);
void ttm_tt_fini(struct ttm_tt *tt);
void ttm_tt_destroy(struct ttm_device *bdev, struct ttm_tt *tt);
int ttm_tt_populate(struct ttm_device *bdev, struct ttm_tt *tt, struct ttm_operation_ctx *ctx);
void ttm_tt_unpopulate(struct ttm_device *bdev, struct ttm_tt *tt);
#endif
