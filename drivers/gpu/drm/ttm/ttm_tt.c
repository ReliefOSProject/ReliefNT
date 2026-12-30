/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/ttm/ttm_bo.h>
#include <linux/export.h>
#include <drm/ttm/ttm_tt.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

int ttm_tt_init(struct ttm_tt *tt, struct ttm_buffer_object *bo, u32 flags,
                enum ttm_caching caching, unsigned long extra_pages)
{
    size_t pages = (bo->base.size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    if (!pages || pages > UINT32_MAX || extra_pages > UINT32_MAX - pages) return -EINVAL;
    tt->num_pages = pages + extra_pages;
    tt->page_flags = flags;
    tt->caching = caching;
    tt->sg = bo->sg;
    tt->pages = kvcalloc(tt->num_pages, sizeof(*tt->pages), GFP_KERNEL);
    return tt->pages ? 0 : -ENOMEM;
}
EXPORT_SYMBOL(ttm_tt_init);

int ttm_sg_tt_init(struct ttm_tt *tt, struct ttm_buffer_object *bo, u32 flags,
                   enum ttm_caching caching)
{
    int ret = ttm_tt_init(tt, bo, flags, caching, 0);
    if (ret) return ret;
    tt->dma_address = kvcalloc(tt->num_pages, sizeof(*tt->dma_address), GFP_KERNEL);
    if (tt->dma_address) return 0;
    ttm_tt_fini(tt);
    return -ENOMEM;
}
EXPORT_SYMBOL(ttm_sg_tt_init);

void ttm_tt_fini(struct ttm_tt *tt)
{
    kvfree(tt->dma_address);
    kvfree(tt->pages);
    tt->pages = NULL;
    tt->dma_address = NULL;
}
EXPORT_SYMBOL(ttm_tt_fini);

int ttm_tt_create(struct ttm_buffer_object *bo, bool zero_alloc)
{
    if (bo->ttm) return 0;
    u32 flags = zero_alloc ? TTM_TT_FLAG_ZERO_ALLOC : 0;
    if (bo->type == ttm_bo_type_sg) flags |= TTM_TT_FLAG_EXTERNAL;
    if (bo->bdev->funcs->ttm_tt_create) {
        bo->ttm = bo->bdev->funcs->ttm_tt_create(bo, flags);
        return bo->ttm ? 0 : -ENOMEM;
    }
    struct ttm_tt *tt = kzalloc(sizeof(*tt), GFP_KERNEL);
    if (!tt) return -ENOMEM;
    int rc = ttm_tt_init(tt, bo, flags, ttm_cached, 0);
    if (rc) kfree(tt);
    else bo->ttm = tt;
    return rc;
}
EXPORT_SYMBOL(ttm_tt_create);

static int ttm_external_pages(struct ttm_tt *tt)
{
    struct scatterlist *sg;
    unsigned int i, n = 0;
    if (!tt->sg) return -EINVAL;
    for_each_sgtable_sg(tt->sg, sg, i) {
        if (sg->offset || !sg_page(sg)) return -EINVAL;
        unsigned int pages = (sg->length + PAGE_SIZE - 1) >> PAGE_SHIFT;
        for (unsigned int j = 0; j < pages && n < tt->num_pages; ++j) {
            tt->pages[n] = sg->page_list ? sg->page_list[j] : nth_page(sg_page(sg), j);
            if (tt->dma_address) tt->dma_address[n] = sg_dma_address(sg) + (u64)j * PAGE_SIZE;
            ++n;
        }
    }
    return n == tt->num_pages ? 0 : -EINVAL;
}

int ttm_tt_populate(struct ttm_device *bdev, struct ttm_tt *tt, struct ttm_operation_ctx *ctx)
{
    if (ttm_tt_is_populated(tt)) return 0;
    int ret;
    if (bdev->funcs->ttm_tt_populate) ret = bdev->funcs->ttm_tt_populate(bdev, tt, ctx);
    else if (tt->page_flags & TTM_TT_FLAG_EXTERNAL) ret = ttm_external_pages(tt);
    else ret = ttm_pool_alloc(&bdev->pool, tt, ctx);
    if (!ret) tt->page_flags |= TTM_TT_FLAG_PRIV_POPULATED;
    return ret;
}
EXPORT_SYMBOL(ttm_tt_populate);

void ttm_tt_unpopulate(struct ttm_device *bdev, struct ttm_tt *tt)
{
    if (!ttm_tt_is_populated(tt)) return;
    if (bdev->funcs->ttm_tt_unpopulate) bdev->funcs->ttm_tt_unpopulate(bdev, tt);
    else if (!(tt->page_flags & TTM_TT_FLAG_EXTERNAL)) ttm_pool_free(&bdev->pool, tt);
    tt->page_flags &= ~TTM_TT_FLAG_PRIV_POPULATED;
}
EXPORT_SYMBOL(ttm_tt_unpopulate);

void ttm_tt_destroy(struct ttm_device *bdev, struct ttm_tt *tt)
{
    if (!tt) return;
    ttm_tt_unpopulate(bdev, tt);
    if (bdev->funcs->ttm_tt_destroy) bdev->funcs->ttm_tt_destroy(bdev, tt);
    else {
        ttm_tt_fini(tt);
        kfree(tt);
    }
}
EXPORT_SYMBOL(ttm_tt_destroy);
