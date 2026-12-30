/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DMA_FENCE_CHAIN_H
#define RELIEFNT_LINUX_DMA_FENCE_CHAIN_H
#include <linux/dma-fence.h>
#include <linux/slab.h>

struct dma_fence_chain {
    struct dma_fence base;
    struct dma_fence *prev;
    u64 prev_seqno;
    struct dma_fence *fence;
    struct dma_fence_cb cb;
    spinlock_t lock;
    spinlock_t links;
    struct list_head pending;
};

static inline struct dma_fence_chain *to_dma_fence_chain(struct dma_fence *f)
{
    return f && dma_fence_is_chain(f) ? container_of(f, struct dma_fence_chain, base) : NULL;
}
static inline struct dma_fence *dma_fence_chain_contained(struct dma_fence *f)
{
    struct dma_fence_chain *chain = to_dma_fence_chain(f);
    return chain ? chain->fence : f;
}
static inline struct dma_fence_chain *dma_fence_chain_alloc(void)
{
    return kmalloc(sizeof(struct dma_fence_chain), GFP_KERNEL);
}
static inline void dma_fence_chain_free(struct dma_fence_chain *chain) { kfree(chain); }
void dma_fence_chain_init(struct dma_fence_chain *chain, struct dma_fence *prev,
                          struct dma_fence *fence, u64 seqno);
struct dma_fence *dma_fence_chain_walk(struct dma_fence *fence);
int dma_fence_chain_find_seqno(struct dma_fence **fence, u64 seqno);
#define dma_fence_chain_for_each(iter, head) \
    for ((iter) = dma_fence_get(head); (iter); (iter) = dma_fence_chain_walk(iter))
#endif
