/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DMA_MAPPING_H
#define RELIEFNT_LINUX_DMA_MAPPING_H
#include <asm/barrier.h>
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
static inline int dma_coerce_mask_and_coherent(struct device *dev, u64 mask)
{
    dev->dma_mask = &dev->coherent_dma_mask;
    return dma_set_mask_and_coherent(dev, mask);
}
static inline unsigned int dma_get_max_seg_size(struct device *dev)
{ return (dev->dma_parms ? dev->dma_parms->max_segment_size : 0) ?: 65536U; }
static inline void dma_set_max_seg_size(struct device *dev, unsigned int size)
{ if (dev->dma_parms) dev->dma_parms->max_segment_size = size; }
static inline unsigned long dma_get_seg_boundary(struct device *dev)
{ return (dev->dma_parms ? dev->dma_parms->segment_boundary_mask : 0) ?: ~0UL; }
static inline unsigned long dma_get_seg_boundary_nr_pages(struct device *dev, unsigned int shift)
{ return ((dev ? dma_get_seg_boundary(dev) : 0xffffffffUL) >> shift) + 1; }
static inline void dma_set_seg_boundary(struct device *dev, unsigned long mask)
{ if (dev->dma_parms) dev->dma_parms->segment_boundary_mask = mask; }
static inline unsigned int dma_get_min_align_mask(struct device *dev)
{ return dev->dma_parms ? dev->dma_parms->min_align_mask : 0; }
static inline void dma_set_min_align_mask(struct device *dev, unsigned int mask)
{ if (dev->dma_parms) dev->dma_parms->min_align_mask = mask; }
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
#define DMA_ATTR_WRITE_COMBINE (1UL << 2)
struct vm_area_struct;
int dma_mmap_attrs(struct device *dev, struct vm_area_struct *vma, void *cpu_addr,
                   dma_addr_t dma_addr, size_t size, unsigned long attrs);
int dma_get_sgtable_attrs(struct device *dev, struct sg_table *sgt, void *cpu_addr,
                          dma_addr_t dma_addr, size_t size, unsigned long attrs);
#define dma_mmap_coherent(dev, vma, cpu, dma, size) dma_mmap_attrs(dev, vma, cpu, dma, size, 0)
#define dma_get_sgtable(dev, sgt, cpu, dma, size) dma_get_sgtable_attrs(dev, sgt, cpu, dma, size, 0)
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
void dma_sync_sg_for_device(struct device *dev, struct scatterlist *sgl, int nents,
                            enum dma_data_direction dir);
void dma_sync_sg_for_cpu(struct device *dev, struct scatterlist *sgl, int nents,
                         enum dma_data_direction dir);
static inline void dma_sync_sgtable_for_device(struct device *dev, struct sg_table *sgt,
                                               enum dma_data_direction dir)
{ dma_sync_sg_for_device(dev, sgt->sgl, sgt->orig_nents, dir); }
static inline void dma_sync_sgtable_for_cpu(struct device *dev, struct sg_table *sgt,
                                            enum dma_data_direction dir)
{ dma_sync_sg_for_cpu(dev, sgt->sgl, sgt->orig_nents, dir); }
#define dma_map_sg(dev, sg, nr, dir) dma_map_sg_attrs(dev, sg, nr, dir, 0)
#define dma_unmap_sg(dev, sg, nr, dir) dma_unmap_sg_attrs(dev, sg, nr, dir, 0)
#endif
