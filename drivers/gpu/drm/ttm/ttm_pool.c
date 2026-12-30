/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/ttm/ttm_bo.h>
#include <linux/export.h>
#include <drm/ttm/ttm_tt.h>
#include <linux/dma-mapping.h>
#include <linux/gfp.h>
#include <linux/slab.h>

void ttm_pool_init(struct ttm_pool *pool, struct device *dev, int nid, bool dma_alloc, bool dma32)
{
    pool->dev = dev;
    pool->nid = nid;
    pool->use_dma_alloc = dma_alloc;
    pool->use_dma32 = dma32;
}
EXPORT_SYMBOL(ttm_pool_init);

void ttm_pool_fini(struct ttm_pool *pool)
{
    pool->dev = NULL;
}
EXPORT_SYMBOL(ttm_pool_fini);

void ttm_pool_free(struct ttm_pool *pool, struct ttm_tt *tt)
{
    for (u32 i = 0; i < tt->num_pages; ++i) {
        if (!tt->pages[i]) continue;
        if (tt->dma_address)
            dma_unmap_single(pool->dev, tt->dma_address[i], PAGE_SIZE, DMA_BIDIRECTIONAL);
        put_page(tt->pages[i]);
        tt->pages[i] = NULL;
    }
}
EXPORT_SYMBOL(ttm_pool_free);

int ttm_pool_alloc(struct ttm_pool *pool, struct ttm_tt *tt, struct ttm_operation_ctx *ctx)
{
    (void)ctx;
    gfp_t flags = GFP_KERNEL;
    if (pool->use_dma32) flags |= GFP_DMA32;
    if (tt->page_flags & TTM_TT_FLAG_ZERO_ALLOC) flags |= __GFP_ZERO;
    if (pool->use_dma_alloc && !tt->dma_address) {
        tt->dma_address = kvcalloc(tt->num_pages, sizeof(*tt->dma_address), GFP_KERNEL);
        if (!tt->dma_address) return -ENOMEM;
    }
    for (u32 i = 0; i < tt->num_pages; ++i) {
        struct page *page = alloc_page(flags);
        if (!page) goto fail;
        if (tt->dma_address) {
            dma_addr_t addr = dma_map_single(pool->dev, page_address(page), PAGE_SIZE,
                                             DMA_BIDIRECTIONAL);
            if (dma_mapping_error(pool->dev, addr)) {
                put_page(page);
                goto fail;
            }
            tt->dma_address[i] = addr;
        }
        tt->pages[i] = page;
    }
    return 0;
fail:
    ttm_pool_free(pool, tt);
    return -ENOMEM;
}
EXPORT_SYMBOL(ttm_pool_alloc);
