/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DMA_RESV_H
#define RELIEFNT_LINUX_DMA_RESV_H
#include <linux/dma-fence.h>

enum dma_resv_usage {
    DMA_RESV_USAGE_KERNEL, DMA_RESV_USAGE_WRITE, DMA_RESV_USAGE_READ, DMA_RESV_USAGE_BOOKKEEP,
};

/* A writer waits for outstanding readers and writers. A reader needs the
 * preceding writers only. Both also include kernel-managed migrations. */
static inline enum dma_resv_usage dma_resv_usage_rw(bool write)
{
    return write ? DMA_RESV_USAGE_READ : DMA_RESV_USAGE_WRITE;
}

struct dma_resv_entry;
struct dma_resv {
    struct dma_resv_entry *entries;
    unsigned count, capacity, attachments;
};

/* Callers hold graphics execution ownership across reserve, submit and
 * publication. get_fences returns an independently owned snapshot. */
void dma_resv_init(struct dma_resv *obj);
void dma_resv_fini(struct dma_resv *obj);
int dma_resv_reserve_fences(struct dma_resv *obj, unsigned int num_fences);
void dma_resv_add_fence(struct dma_resv *obj, struct dma_fence *fence, enum dma_resv_usage usage);
int dma_resv_get_fences(struct dma_resv *obj, enum dma_resv_usage usage,
                        unsigned int *num_fences, struct dma_fence ***fences);
bool dma_resv_test_signaled(struct dma_resv *obj, enum dma_resv_usage usage);
#endif
