/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_HIGHMEM_H
#define RELIEFNT_LINUX_HIGHMEM_H
#include <linux/mm.h>
/* All managed RAM is permanently mapped in the x86-64 direct map. */
static inline void *kmap_local_page(struct page *page) { return page_address(page); }
static inline void kunmap_local(const void *addr) { (void)addr; }
#endif
