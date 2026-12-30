/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_DMA_FENCE_UNWRAP_H
#define _LINUX_DMA_FENCE_UNWRAP_H
#include <linux/dma-fence-array.h>
#include <linux/dma-fence-chain.h>

struct dma_fence_unwrap {
    struct dma_fence *chain;
    struct dma_fence *array;
    unsigned int index;
};

struct dma_fence *dma_fence_unwrap_first(struct dma_fence *head, struct dma_fence_unwrap *cursor);
struct dma_fence *dma_fence_unwrap_next(struct dma_fence_unwrap *cursor);
struct dma_fence *__dma_fence_unwrap_merge(unsigned int count, struct dma_fence **fences,
                                            struct dma_fence_unwrap *cursors);
#define dma_fence_unwrap_for_each(fence, cursor, head) \
    for ((fence) = dma_fence_unwrap_first(head, cursor); (fence); \
         (fence) = dma_fence_unwrap_next(cursor))
#define dma_fence_unwrap_merge(...) ({ \
    struct dma_fence *__items[] = { __VA_ARGS__ }; \
    struct dma_fence_unwrap __cursors[sizeof(__items) / sizeof(__items[0])]; \
    __dma_fence_unwrap_merge(sizeof(__items) / sizeof(__items[0]), __items, __cursors); \
})
#endif
