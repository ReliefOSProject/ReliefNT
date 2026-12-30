/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SCATTERLIST_H
#define RELIEFNT_LINUX_SCATTERLIST_H
#include <linux/mm.h>
#include <linux/types.h>
#include <reliefnt/mm.h>

/* Tables may span chained chunks. Page-backed entries borrow the supplied
 * page. sg_set_buf embeds the direct-mapped page view in the stable entry. */
struct scatterlist {
    unsigned long page_link;
    unsigned int offset, length;
    dma_addr_t dma_address;
    unsigned int dma_length;
    struct page direct_page;
    /* Original descriptors for runs coalesced across allocation boundaries. */
    struct page **page_list;
};
struct sg_table {
    struct scatterlist *sgl;
    unsigned int nents, orig_nents;
};
#define SG_CHAIN 0x01UL
#define SG_END 0x02UL
#define SG_PAGE_LINK_MASK (SG_CHAIN | SG_END)
#define sg_dma_address(sg) ((sg)->dma_address)
#define sg_dma_len(sg) ((sg)->dma_length)

static inline bool sg_is_last(const struct scatterlist *sg) { return sg->page_link & SG_END; }
static inline bool sg_is_chain(const struct scatterlist *sg) { return sg->page_link & SG_CHAIN; }
static inline struct scatterlist *sg_chain_ptr(const struct scatterlist *sg)
{
    return (struct scatterlist *)(sg->page_link & ~SG_PAGE_LINK_MASK);
}
static inline void sg_chain(struct scatterlist *prev, unsigned int count, struct scatterlist *next)
{
    prev[count - 1] = (struct scatterlist){ .page_link = (unsigned long)next | SG_CHAIN };
}
static inline void sg_mark_end(struct scatterlist *sg)
{
    sg->page_link = (sg->page_link & ~SG_CHAIN) | SG_END;
}
static inline void sg_unmark_end(struct scatterlist *sg) { sg->page_link &= ~SG_END; }
static inline struct scatterlist *sg_next(struct scatterlist *sg)
{
    if (sg_is_last(sg))
        return NULL;
    ++sg;
    return sg_is_chain(sg) ? sg_chain_ptr(sg) : sg;
}
static inline struct page *sg_page(const struct scatterlist *sg)
{
    return (struct page *)(sg->page_link & ~SG_PAGE_LINK_MASK);
}
static inline void sg_set_page(struct scatterlist *sg, struct page *page,
                               unsigned int length, unsigned int offset)
{
    sg->page_link = (unsigned long)page | (sg->page_link & SG_END);
    sg->page_list = NULL;
    sg->offset = offset;
    sg->length = length;
}
static inline void sg_set_buf(struct scatterlist *sg, const void *buf, unsigned int length)
{
    uintptr_t address = (uintptr_t)buf;
    sg->direct_page = (struct page){ .virtual = (void *)(address & PAGE_MASK) };
    sg_set_page(sg, &sg->direct_page, length, address & ~PAGE_MASK);
}
static inline void *sg_virt(const struct scatterlist *sg)
{
    struct page *page = sg_page(sg);
    return page && page_address(page) ? (u8 *)page_address(page) + sg->offset : NULL;
}
static inline phys_addr_t sg_phys(const struct scatterlist *sg)
{
    return mm_virt_to_phys(sg_virt(sg));
}
#define for_each_sg(sgl, sg, nr, i) \
    for ((i) = 0, (sg) = (sgl); (i) < (nr); ++(i), (sg) = sg_next(sg))
#define for_each_sgtable_sg(sgt, sg, i) for_each_sg((sgt)->sgl, sg, (sgt)->orig_nents, i)
#define for_each_sgtable_dma_sg(sgt, sg, i) for_each_sg((sgt)->sgl, sg, (sgt)->nents, i)
void sg_init_table(struct scatterlist *sgl, unsigned int nents);
static inline void sg_init_one(struct scatterlist *sg, const void *buf, unsigned int length)
{
    sg_init_table(sg, 1);
    sg_set_buf(sg, buf, length);
}
int sg_alloc_table(struct sg_table *table, unsigned int nents, gfp_t gfp);
int sg_alloc_table_from_pages_segment(struct sg_table *sgt, struct page **pages,
                                     unsigned int n_pages, unsigned int offset,
                                     unsigned long size, unsigned int max_segment, gfp_t gfp);
static inline int sg_alloc_table_from_pages(struct sg_table *sgt, struct page **pages,
                                           unsigned int n_pages, unsigned int offset,
                                           unsigned long size, gfp_t gfp)
{
    return sg_alloc_table_from_pages_segment(sgt, pages, n_pages, offset, size, UINT32_MAX, gfp);
}
void sg_free_table(struct sg_table *table);
int sg_alloc_table_chained(struct sg_table *table, int nents, struct scatterlist *first_chunk,
                           unsigned int nents_first_chunk);
void sg_free_table_chained(struct sg_table *table, unsigned int nents_first_chunk);
#endif
