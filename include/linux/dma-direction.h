/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DMA_DIRECTION_H
#define RELIEFNT_LINUX_DMA_DIRECTION_H
#include <stdbool.h>
enum dma_data_direction {
    DMA_BIDIRECTIONAL = 0, DMA_TO_DEVICE = 1, DMA_FROM_DEVICE = 2, DMA_NONE = 3,
};
static inline bool valid_dma_direction(enum dma_data_direction dir)
{
    return dir == DMA_BIDIRECTIONAL || dir == DMA_TO_DEVICE || dir == DMA_FROM_DEVICE;
}
#endif
