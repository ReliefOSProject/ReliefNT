/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_DMA_FENCE_ARRAY_H
#define _LINUX_DMA_FENCE_ARRAY_H
#include <linux/dma-fence.h>
#include <linux/irq_work.h>

struct dma_fence_array;
struct dma_fence_array_cb {
    struct dma_fence_cb cb;
    struct dma_fence_array *array;
};
struct dma_fence_array {
    struct dma_fence base;
    spinlock_t lock;
    unsigned int num_fences;
    atomic_t num_pending;
    struct dma_fence **fences;
    struct irq_work work;
    struct dma_fence_array_cb callbacks[];
};

static inline struct dma_fence_array *to_dma_fence_array(struct dma_fence *f)
{
    return f && dma_fence_is_array(f) ? container_of(f, struct dma_fence_array, base) : NULL;
}
struct dma_fence_array *dma_fence_array_alloc(int num_fences);
void dma_fence_array_init(struct dma_fence_array *array, int num_fences, struct dma_fence **fences,
                          u64 context, unsigned int seqno, bool signal_on_any);
struct dma_fence_array *dma_fence_array_create(int num_fences, struct dma_fence **fences,
                                               u64 context, unsigned int seqno, bool signal_on_any);
bool dma_fence_match_context(struct dma_fence *fence, u64 context);
struct dma_fence *dma_fence_array_first(struct dma_fence *head);
struct dma_fence *dma_fence_array_next(struct dma_fence *head, unsigned int index);
#define dma_fence_array_for_each(fence, index, head) \
    for ((index) = 0, (fence) = dma_fence_array_first(head); (fence); \
         (fence) = dma_fence_array_next((head), ++(index)))
#endif
