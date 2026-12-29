/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DMA_RESV_H
#define RELIEFNT_DMA_RESV_H
#include <linux/dma-resv.h>

/* Native queues order their own submissions in hardware. Imported sync_file
 * dependencies have no such guarantee, even on the same physical adapter. */
int dma_resv_import_fences(struct dma_resv *obj, struct dma_fence *const *fences,
                           unsigned int count, enum dma_resv_usage usage);
bool dma_resv_imports_signaled(struct dma_resv *obj, enum dma_resv_usage usage);
#endif
