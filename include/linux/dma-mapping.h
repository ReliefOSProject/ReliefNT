/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DMA_MAPPING_H
#define RELIEFNT_LINUX_DMA_MAPPING_H
#include <linux/device.h>
#include <linux/dma-direction.h>
#include <linux/errno.h>
#include <linux/types.h>
#include <linux/scatterlist.h>

#define DMA_BIT_MASK(n) ((n) == 64 ? UINT64_MAX : ((1ULL << (n)) - 1))
#define DMA_MAPPING_ERROR (~(dma_addr_t)0)
static inline u64 dma_get_mask(struct device *dev)
{
    return dev->dma_mask && *dev->dma_mask ? *dev->dma_mask : DMA_BIT_MASK(32);
}
static inline int dma_set_mask(struct device *dev, u64 mask)
{
    if (!dev->dma_mask || !mask) return -EIO;
    *dev->dma_mask = mask;
    return 0;
}
static inline int dma_set_coherent_mask(struct device *dev, u64 mask)
{
    if (!mask) return -EIO;
    dev->coherent_dma_mask = mask;
    return 0;
}
static inline int dma_set_mask_and_coherent(struct device *dev, u64 mask)
{
    int ret = dma_set_mask(dev, mask);
    return ret ? ret : dma_set_coherent_mask(dev, mask);
}
static inline int dma_mapping_error(struct device *dev, dma_addr_t address)
{
    (void)dev;
    return address == DMA_MAPPING_ERROR ? -ENOMEM : 0;
}

void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *handle, gfp_t gfp);
void dma_free_coherent(struct device *dev, size_t size, void *cpu_addr, dma_addr_t dma_handle);
dma_addr_t dma_map_single(struct device *dev, void *cpu_addr, size_t size,
                          enum dma_data_direction dir);
void dma_unmap_single(struct device *dev, dma_addr_t dma_addr, size_t size,
                      enum dma_data_direction dir);
void dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr, size_t size,
                             enum dma_data_direction dir);
void dma_sync_single_for_device(struct device *dev, dma_addr_t addr, size_t size,
                                enum dma_data_direction dir);
#define DMA_ATTR_SKIP_CPU_SYNC (1UL << 5)
unsigned int dma_map_sg_attrs(struct device *dev, struct scatterlist *sgl, int nents,
                              enum dma_data_direction dir, unsigned long attrs);
void dma_unmap_sg_attrs(struct device *dev, struct scatterlist *sgl, int nents,
                        enum dma_data_direction dir, unsigned long attrs);
int dma_map_sgtable(struct device *dev, struct sg_table *sgt, enum dma_data_direction dir,
                    unsigned long attrs);
static inline void dma_unmap_sgtable(struct device *dev, struct sg_table *sgt,
                                      enum dma_data_direction dir, unsigned long attrs)
{
    dma_unmap_sg_attrs(dev, sgt->sgl, sgt->orig_nents, dir, attrs);
}
#define dma_map_sg(dev, sg, nr, dir) dma_map_sg_attrs(dev, sg, nr, dir, 0)
#define dma_unmap_sg(dev, sg, nr, dir) dma_unmap_sg_attrs(dev, sg, nr, dir, 0)
#endif
