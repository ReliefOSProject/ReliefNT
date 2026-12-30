/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _TTM_POOL_H_
#define _TTM_POOL_H_
#include <linux/types.h>
struct device;
struct ttm_tt;
struct ttm_operation_ctx;

struct ttm_pool {
    struct device *dev;
    int nid;
    bool use_dma_alloc, use_dma32;
};
int ttm_pool_alloc(struct ttm_pool *pool, struct ttm_tt *tt, struct ttm_operation_ctx *ctx);
void ttm_pool_free(struct ttm_pool *pool, struct ttm_tt *tt);
void ttm_pool_init(struct ttm_pool *pool, struct device *dev, int nid, bool use_dma_alloc,
                   bool use_dma32);
void ttm_pool_fini(struct ttm_pool *pool);
#endif
