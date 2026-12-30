/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_VMALLOC_H
#define _LINUX_VMALLOC_H
#include <asm/pgtable.h>
#include <linux/mm.h>

#define VM_IOREMAP       0x00000001
#define VM_ALLOC         0x00000002
#define VM_MAP           0x00000004
#define VM_USERMAP       0x00000008
#define VM_DMA_COHERENT  0x00000010
#define VM_UNINITIALIZED 0x00000020
#define VM_NO_GUARD      0x00000040
#define VM_MAP_PUT_PAGES 0x00000200

struct vm_struct {
    struct vm_struct *next;
    void *addr;
    unsigned long size, flags;
    struct page **pages;
    unsigned int nr_pages;
    phys_addr_t phys_addr;
    const void *caller;
};

void *vmap(struct page **pages, unsigned int count, unsigned long flags, pgprot_t prot);
void vunmap(const void *addr);
void vfree(const void *addr);
void *__vmalloc_noprof(unsigned long size, gfp_t gfp_mask);
void *vmalloc_noprof(unsigned long size);
void *vmalloc_user_noprof(unsigned long size);
void *vmalloc_32_noprof(unsigned long size);
void *vmalloc_32_user_noprof(unsigned long size);
void *vzalloc_noprof(unsigned long size);
void *vmalloc_node_noprof(unsigned long size, int node);
void *vzalloc_node_noprof(unsigned long size, int node);
void *vcalloc_noprof(size_t n, size_t size);
int remap_vmalloc_range(struct vm_area_struct *vma, void *addr, unsigned long pgoff);
#define __vmalloc(...) __vmalloc_noprof(__VA_ARGS__)
#define vmalloc(...) vmalloc_noprof(__VA_ARGS__)
#define vmalloc_node(...) vmalloc_node_noprof(__VA_ARGS__)
#define vmalloc_user(...) vmalloc_user_noprof(__VA_ARGS__)
#define vmalloc_32(...) vmalloc_32_noprof(__VA_ARGS__)
#define vmalloc_32_user(...) vmalloc_32_user_noprof(__VA_ARGS__)
#define vzalloc(...) vzalloc_noprof(__VA_ARGS__)
#define vzalloc_node(...) vzalloc_node_noprof(__VA_ARGS__)
#define vcalloc(...) vcalloc_noprof(__VA_ARGS__)
#endif
