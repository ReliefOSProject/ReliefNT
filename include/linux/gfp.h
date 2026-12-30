/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_GFP_H
#define RELIEFNT_LINUX_GFP_H
#include <linux/gfp_types.h>
#include <linux/mm_types.h>
#define MAX_PAGE_ORDER 10
struct page *alloc_pages(gfp_t gfp, unsigned int order);
void __free_pages(struct page *page, unsigned int order);
static inline struct page *alloc_page(gfp_t gfp) { return alloc_pages(gfp, 0); }
static inline void __free_page(struct page *page) { __free_pages(page, 0); }
#endif
