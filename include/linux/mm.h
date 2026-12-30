/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_MM_H
#define RELIEFNT_LINUX_MM_H
#include <linux/fs.h>
#include <linux/gfp.h>
bool is_vmalloc_addr(const void *addr);
struct page *vmalloc_to_page(const void *addr);
unsigned long vmalloc_to_pfn(const void *addr);
#define PAGE_ALIGN(addr) (((addr) + PAGE_SIZE - 1) & PAGE_MASK)
typedef unsigned long vm_flags_t;
#define VM_READ       0x00000001UL
#define VM_WRITE      0x00000002UL
#define VM_EXEC       0x00000004UL
#define VM_SHARED     0x00000008UL
#define VM_MAYREAD    0x00000010UL
#define VM_MAYWRITE   0x00000020UL
#define VM_MAYEXEC    0x00000040UL
#define VM_MAYSHARE   0x00000080UL
#define VM_PFNMAP     0x00000400UL
#define VM_IO         0x00004000UL
#define VM_DONTEXPAND 0x00040000UL
#define VM_NORESERVE  0x00200000UL
#define VM_DONTDUMP   0x04000000UL
#define VM_MIXEDMAP   0x10000000UL

struct vm_fault;
struct vm_operations_struct {
    void (*open)(struct vm_area_struct *vma);
    void (*close)(struct vm_area_struct *vma);
    vm_fault_t (*fault)(struct vm_fault *vmf);
};

/* Each driver callback receives the current slice, including the offset
 * of that slice after a split. The callback address itself is temporary. */
struct vm_area_struct {
    unsigned long vm_start, vm_end;
    vm_flags_t vm_flags;
    pgoff_t vm_pgoff;
    pgprot_t vm_page_prot;
    struct file *vm_file;
    const struct vm_operations_struct *vm_ops;
    void *vm_private_data;
    struct device_mapping *native_mapping;
    struct device_mmap_pages *native_pages;
    struct vm_fault *native_fault;
    bool native_installed;
};

static inline void vma_set_anonymous(struct vm_area_struct *vma)
{
    vma->vm_ops = NULL;
}
static inline bool vma_is_anonymous(struct vm_area_struct *vma)
{
    return !vma->vm_ops;
}

struct vm_fault {
    struct vm_area_struct *vma;
    gfp_t gfp_mask;
    pgoff_t pgoff;
    unsigned long address, real_address;
    enum fault_flag flags;
    struct page *page;
    phys_addr_t native_phys;
};

struct address_space;
void unmap_mapping_range(struct address_space *mapping, loff_t start, loff_t len, int even_cows);
int remap_pfn_range(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn,
                    unsigned long size, pgprot_t prot);
int vm_insert_page(struct vm_area_struct *vma, unsigned long addr, struct page *page);
int vm_map_pages(struct vm_area_struct *vma, struct page **pages, unsigned long num);
int vm_map_pages_zero(struct vm_area_struct *vma, struct page **pages, unsigned long num);
vm_fault_t vmf_insert_pfn(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn);
vm_fault_t vmf_insert_page(struct vm_area_struct *vma, unsigned long addr, struct page *page);
static inline int io_remap_pfn_range(struct vm_area_struct *vma, unsigned long addr,
                                     unsigned long pfn, unsigned long size, pgprot_t prot)
{
    return remap_pfn_range(vma, addr, pfn, size, prot);
}

void vma_set_file(struct vm_area_struct *vma, struct file *file);
static inline unsigned long vma_pages(const struct vm_area_struct *vma)
{
    return (vma->vm_end - vma->vm_start) >> PAGE_SHIFT;
}
static inline void vm_flags_set(struct vm_area_struct *vma, vm_flags_t flags)
{
    vma->vm_flags |= flags;
}
static inline void vm_flags_clear(struct vm_area_struct *vma, vm_flags_t flags)
{
    vma->vm_flags &= ~flags;
}
#endif
