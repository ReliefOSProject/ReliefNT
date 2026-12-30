/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PAGEMAP_H
#define _LINUX_PAGEMAP_H
#include <linux/fs.h>
#include <linux/mm.h>

size_t fault_in_writeable(char __user *addr, size_t size);
size_t fault_in_subpage_writeable(char __user *addr, size_t size);
size_t fault_in_safe_writeable(const char __user *addr, size_t size);
size_t fault_in_readable(const char __user *addr, size_t size);

static inline gfp_t mapping_gfp_mask(struct address_space *mapping)
{
    return mapping->gfp_mask;
}

static inline void mapping_set_gfp_mask(struct address_space *mapping, gfp_t mask)
{
    mapping->gfp_mask = mask;
}

static inline bool set_page_dirty(struct page *page)
{
    return !(__atomic_fetch_or(&page->flags, 1UL, __ATOMIC_RELAXED) & 1UL);
}

static inline bool PageDirty(struct page *page)
{
    return __atomic_load_n(&page->flags, __ATOMIC_RELAXED) & 1UL;
}

static inline void mark_page_accessed(struct page *page)
{
    __atomic_fetch_or(&page->flags, 2UL, __ATOMIC_RELAXED);
}
#endif
