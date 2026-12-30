/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LINUX_DMAPOOL_H
#define LINUX_DMAPOOL_H
#include <linux/gfp.h>
#include <linux/types.h>

struct device;
struct dma_pool;
/// Create a coherent DMA block pool, optionally forbidding boundary crossings.
struct dma_pool *dma_pool_create(const char *name, struct device *dev, size_t size,
                                 size_t align, size_t boundary);
/// Destroy a pool after returning all outstanding blocks.
void dma_pool_destroy(struct dma_pool *pool);
/// Allocate one coherent block and report its device address.
void *dma_pool_alloc(struct dma_pool *pool, gfp_t flags, dma_addr_t *handle);
/// Release a block and its matching DMA address to the same pool.
void dma_pool_free(struct dma_pool *pool, void *cpu, dma_addr_t handle);
static inline void *dma_pool_zalloc(struct dma_pool *pool, gfp_t flags, dma_addr_t *handle)
{ return dma_pool_alloc(pool, flags | __GFP_ZERO, handle); }
struct dma_pool *dmam_pool_create(const char *name, struct device *dev, size_t size,
                                  size_t align, size_t boundary);
void dmam_pool_destroy(struct dma_pool *pool);
#endif
