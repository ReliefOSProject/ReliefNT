/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-mapping.h>
#include <linux/export.h>
#include <linux/slab.h>

void sg_init_table(struct scatterlist *sgl, unsigned int nents)
{
    if (!nents) return;
    __builtin_memset(sgl, 0, sizeof(*sgl) * nents);
    sg_mark_end(&sgl[nents - 1]);
}
EXPORT_SYMBOL(sg_init_table);

/** @brief Allocate a linear scatterlist with no ownership of the described pages. */
int sg_alloc_table(struct sg_table *table, unsigned int nents, gfp_t gfp)
{
    *table = (struct sg_table){0};
    if (!nents || nents > INT32_MAX) return -EINVAL;
    struct scatterlist *sgl = kmalloc_array(nents, sizeof(*sgl), gfp);
    if (!sgl) return -ENOMEM;
    sg_init_table(sgl, nents);
    *table = (struct sg_table){.sgl = sgl, .nents = nents, .orig_nents = nents};
    return 0;
}
EXPORT_SYMBOL(sg_alloc_table);

/** @brief Merge physically adjacent pages while respecting the maximum DMA segment.
 * The table copies descriptors' addresses. The caller owns the page references.
 */
int sg_alloc_table_from_pages_segment(struct sg_table *sgt, struct page **pages,
                                     unsigned int n_pages, unsigned int offset,
                                     unsigned long size, unsigned int max_segment, gfp_t gfp)
{
    max_segment &= PAGE_MASK;
    if (!sgt || !pages || !n_pages || offset >= PAGE_SIZE || !max_segment || !size ||
        size > n_pages * PAGE_SIZE - offset)
        return -EINVAL;
    unsigned int count = (offset + size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    unsigned int nents = 0, run = 0;
    uint64_t prev = 0;
    for (unsigned int i = 0; i < count; ++i) {
        if (!pages[i] || !page_address(pages[i])) return -EINVAL;
        uint64_t phys = mm_virt_to_phys(page_address(pages[i]));
        if (!phys || (phys & (PAGE_SIZE - 1))) return -EINVAL;
        if (!run || phys != prev + PAGE_SIZE || run == max_segment) {
            ++nents;
            run = 0;
        }
        run += PAGE_SIZE;
        prev = phys;
    }
    struct scatterlist *sgl = kmalloc(nents * sizeof(*sgl) + count * sizeof(*pages), gfp);
    if (!sgl) return -ENOMEM;
    sg_init_table(sgl, nents);
    struct page **saved = (struct page **)(sgl + nents);
    __builtin_memcpy(saved, pages, count * sizeof(*saved));
    unsigned int i = 0;
    for (unsigned int entry = 0; entry < nents; ++entry) {
        unsigned int first = i++;
        uint64_t base = mm_virt_to_phys(page_address(saved[first]));
        while (i < count && (i - first) * PAGE_SIZE < max_segment &&
               mm_virt_to_phys(page_address(saved[i])) == base + (i - first) * PAGE_SIZE)
            ++i;
        unsigned int bytes = (i - first) * PAGE_SIZE - offset;
        if (bytes > size) bytes = size;
        sg_set_page(&sgl[entry], saved[first], bytes, offset);
        sgl[entry].page_list = saved + first;
        size -= bytes;
        offset = 0;
    }
    *sgt = (struct sg_table){ .sgl = sgl, .orig_nents = nents, .nents = nents };
    return 0;
}
EXPORT_SYMBOL(sg_alloc_table_from_pages_segment);

void sg_free_table(struct sg_table *table)
{
    kfree(table->sgl);
    *table = (struct sg_table){0};
}
EXPORT_SYMBOL(sg_free_table);

void dma_unmap_sg_attrs(struct device *dev, struct scatterlist *sgl, int nents,
                        enum dma_data_direction dir, unsigned long attrs)
{
    (void)attrs;
    struct scatterlist *sg = sgl;
    for (int i = 0; i < nents && sg; ++i, sg = sg_next(sg)) {
        if (!sg_dma_len(sg)) continue;
        dma_unmap_single(dev, sg_dma_address(sg), sg_dma_len(sg), dir);
        sg_dma_len(sg) = 0;
        sg_dma_address(sg) = DMA_MAPPING_ERROR;
    }
}
EXPORT_SYMBOL(dma_unmap_sg_attrs);

/** @brief Map each segment against the importing device's aperture.
 * This direct DMA implementation preserves segment boundaries. On failure
 * no successfully mapped prefix survives, even with a short input list.
 */
unsigned int dma_map_sg_attrs(struct device *dev, struct scatterlist *sgl, int nents,
                              enum dma_data_direction dir, unsigned long attrs)
{
    if (!dev || nents <= 0 || !valid_dma_direction(dir) ||
        (attrs & ~DMA_ATTR_SKIP_CPU_SYNC)) return 0;
    struct scatterlist *sg = sgl;
    int i = 0;
    for (; i < nents && sg; ++i, sg = sg_next(sg)) {
        dma_addr_t addr = dma_map_single(dev, sg_virt(sg), sg->length, dir);
        if (dma_mapping_error(dev, addr)) break;
        sg_dma_address(sg) = addr;
        sg_dma_len(sg) = sg->length;
    }
    if (i == nents) return (unsigned int)i;
    dma_unmap_sg_attrs(dev, sgl, i, dir, attrs);
    return 0;
}
EXPORT_SYMBOL(dma_map_sg_attrs);

int dma_map_sgtable(struct device *dev, struct sg_table *sgt, enum dma_data_direction dir,
                    unsigned long attrs)
{
    if (!sgt || !sgt->orig_nents || sgt->orig_nents > INT32_MAX) return -EINVAL;
    unsigned int mapped = dma_map_sg_attrs(dev, sgt->sgl, sgt->orig_nents, dir, attrs);
    if (!mapped) return -EIO;
    sgt->nents = mapped;
    return 0;
}
EXPORT_SYMBOL(dma_map_sgtable);

void dma_sync_sg_for_device(struct device *dev, struct scatterlist *sgl, int nents,
                            enum dma_data_direction dir)
{
    struct scatterlist *sg;
    int i;
    for_each_sg(sgl, sg, nents, i)
        dma_sync_single_for_device(dev, sg_dma_address(sg), sg_dma_len(sg), dir);
}
EXPORT_SYMBOL(dma_sync_sg_for_device);

void dma_sync_sg_for_cpu(struct device *dev, struct scatterlist *sgl, int nents,
                         enum dma_data_direction dir)
{
    struct scatterlist *sg;
    int i;
    for_each_sg(sgl, sg, nents, i)
        dma_sync_single_for_cpu(dev, sg_dma_address(sg), sg_dma_len(sg), dir);
}
EXPORT_SYMBOL(dma_sync_sg_for_cpu);
