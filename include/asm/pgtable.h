/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_PGTABLE_H
#define _ASM_X86_PGTABLE_H
#include <linux/mm_types.h>

#define PAGE_KERNEL    ((pgprot_t)((1UL << 63) | 3))
#define PAGE_KERNEL_RO ((pgprot_t)((1UL << 63) | 1))
#define pgprot_val(x) ((unsigned long)(x))
#define __pgprot(x) ((pgprot_t)(x))

#define VMALLOC_START 0xffffffa000000000UL
#define VMALLOC_END   0xffffffafffffffffUL
int vmap_pages_range_noflush(unsigned long addr, unsigned long end, pgprot_t prot,
                             struct page **pages, unsigned int page_shift);
void vunmap_range(unsigned long addr, unsigned long end);
#endif
