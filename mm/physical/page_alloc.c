/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/gfp.h>
#include <linux/slab.h>
#include <reliefnt/mm.h>
#include <reliefnt/export.h>

/** @brief Resolve both managed pages and borrowed direct-map descriptors. */
phys_addr_t page_to_phys(const struct page *page)
{
    return page->head ? page->phys : mm_virt_to_phys(page->virtual);
}
EXPORT_SYMBOL(page_to_phys);

static void release_run(struct page *head)
{
    mm_free_pages(head->phys, 1U << head->order);
    kfree(head);
}

/** @brief Allocate zeroed, physically consecutive, naturally aligned direct-map pages.
 * The run remains allocated until the last reference, including a tail reference.
 */
struct page *alloc_pages(gfp_t gfp, unsigned int order)
{
    if (order > MAX_PAGE_ORDER || (gfp & GFP_DMA && gfp & GFP_DMA32))
        return NULL;
    unsigned int count = 1U << order;
    uint64_t mask = gfp & GFP_DMA ? 0xffffffULL : gfp & GFP_DMA32 ? UINT32_MAX : UINT64_MAX;
    struct page *pages = kcalloc(count, sizeof(*pages), gfp);
    if (!pages) return NULL;
    uint64_t phys = mm_alloc_aligned_pages_below(count, mask);
    if (!phys) {
        kfree(pages);
        return NULL;
    }
    for (unsigned int i = 0; i < count; ++i) {
        pages[i].head = pages;
        pages[i].phys = phys + i * PAGE_SIZE;
        pages[i].virtual = mm_phys_to_virt(pages[i].phys);
    }
    pages->order = order;
    pages->release = release_run;
    refcount_set(&pages->_refcount, 1);
    return pages;
}
EXPORT_SYMBOL(alloc_pages);

/** @brief Release an allocation with its original order, deferring pinned runs. */
void __free_pages(struct page *page, unsigned int order)
{
    if (page && page == page->head && page->order == order) put_page(page);
}
EXPORT_SYMBOL(__free_pages);
