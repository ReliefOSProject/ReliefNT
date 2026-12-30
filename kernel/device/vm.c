/* SPDX-License-Identifier: Apache-2.0 */
#include "vm_internal.h"
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <reliefnt/export.h>

struct mapped_page {
    phys_addr_t phys;
    struct page *page;
};

/* Shared PFNs stay stable across fork and mremap. The per-view policy tree
 * controls cache aliases. This table owns the file and managed page pins. */
struct device_mmap_pages {
    struct vm_area_struct initial;
    unsigned long count;
    struct mapped_page pages[];
};

/* Called after every alias has lost its PTE and the TLB shootdown finished.
 * Forked views share this table, so releasing the same slot twice is harmless. */
void device_vma_invalidate_pages(struct device_mmap_pages *backing,
                                 unsigned long first, unsigned long count)
{
    if (!backing || first >= backing->count || count > backing->count - first) return;
    for (unsigned long i = first; i < first + count; ++i) {
        struct page *page = backing->pages[i].page;
        backing->pages[i] = (struct mapped_page){0};
        if (page) put_page(page);
    }
}

static int allocate_backing(struct vm_area_struct *vma)
{
    if (vma->native_pages) return 0;
    if (vma->vm_end <= vma->vm_start || ((vma->vm_end | vma->vm_start) & (PAGE_SIZE - 1)))
        return -EINVAL;
    unsigned long count = vma_pages(vma);
    if (count - 1 > UINT64_MAX - vma->vm_pgoff) return -EINVAL;
    struct device_mmap_pages *backing = kzalloc(sizeof(*backing) + count * sizeof(struct mapped_page),
                                                GFP_KERNEL);
    if (!backing) return -ENOMEM;
    backing->count = count;
    vma->native_pages = backing;
    return 0;
}

static void release_pages(struct device_mmap_pages *backing)
{
    if (!backing) return;
    for (unsigned long i = 0; i < backing->count; ++i)
        if (backing->pages[i].page) put_page(backing->pages[i].page);
    kfree(backing);
}

static void mapping_release(void *context)
{
    struct device_mmap_pages *backing = context;
    struct vm_area_struct *vma = &backing->initial;
    /* Admission can fail after mmap returned successfully but before the
     * first VMA took ownership of the driver's initial private data. */
    if (!vma->native_installed && vma->vm_ops && vma->vm_ops->close)
        vma->vm_ops->close(vma);
    struct file *file = vma->vm_file;
    release_pages(backing);
    fput(file);
}

static uint64_t mapping_phys(void *context, uint64_t offset)
{
    struct device_mmap_pages *backing = context;
    return backing->pages[offset >> PAGE_SHIFT].phys;
}

static int adopt_backing(struct vm_area_struct *vma)
{
    bool faultable = vma->vm_ops && vma->vm_ops->fault;
    if (!vma->vm_file || !(vma->vm_flags & VM_MAYSHARE) ||
        (!vma->native_pages && !faultable))
        return -EINVAL;
    if (vma->vm_flags & VM_EXEC) return -EACCES;
    int ret = allocate_backing(vma);
    if (ret) return ret;
    struct device_mmap_pages *backing = vma->native_pages;
    if (vma_pages(vma) != backing->count ||
        backing->count - 1 > UINT64_MAX - vma->vm_pgoff) return -EINVAL;
    if (!faultable) {
        for (unsigned long i = 0; i < backing->count; ++i)
            if (!backing->pages[i].phys) return -EINVAL;
    }
    vm_flags_clear(vma, VM_MAYEXEC);
    struct file *file = get_file(vma->vm_file);
    if (!file) return -ENOMEM;
    backing->initial = *vma;
    backing->initial.vm_file = file;
    const struct device_mapping_info info = {
        .length = vma->vm_end - vma->vm_start, .max_prot = (vma->vm_flags >> 4) & 3u,
        .can_split = true, .can_move = true, .linux_vma = &backing->initial,
        .faultable = faultable,
    };
    static const struct device_mapping_operations ops = {
        .release = mapping_release, .physical = mapping_phys,
    };
    ret = device_mapping_create(file->f_op ? file->f_op->owner : NULL,
                                &ops, backing, &info, &vma->native_mapping);
    if (ret) fput(file);
    return ret;
}

/** @copydoc device_mmap_finish */
int device_mmap_finish(struct vm_area_struct *vma, int result)
{
    if (vma->native_mapping && !result && !vma->native_pages) return 0;
    if (!result) {
        result = vma->native_mapping ? -EINVAL : adopt_backing(vma);
        if (!result) return 0;
        if (vma->vm_ops && vma->vm_ops->close) vma->vm_ops->close(vma);
    }
    device_mapping_put(vma->native_mapping);
    vma->native_mapping = NULL;
    release_pages(vma->native_pages);
    vma->native_pages = NULL;
    return result;
}

static bool valid_address(const struct vm_area_struct *vma, unsigned long address)
{
    return !(address & (PAGE_SIZE - 1)) && address >= vma->vm_start && address < vma->vm_end;
}

/** @brief Stage a contiguous PFN range. The VM checks the platform cache
 * policy for every PFN before replacing a MAP_FIXED destination.
 */
int remap_pfn_range(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn,
                    unsigned long size, pgprot_t prot)
{
    if (!valid_address(vma, addr) || !pfn || !size || size > vma->vm_end - addr ||
        (size & (PAGE_SIZE - 1)) || vma->native_fault || (vma->vm_flags & VM_MIXEDMAP))
        return -EINVAL;
    if (prot != vma->vm_page_prot) return -EOPNOTSUPP;
    unsigned long count = size >> PAGE_SHIFT;
    if (pfn > (UINT64_MAX >> PAGE_SHIFT) - (count - 1)) return -EINVAL;
    int ret = allocate_backing(vma);
    if (ret) return ret;
    unsigned long first = (addr - vma->vm_start) >> PAGE_SHIFT;
    if (first >= vma->native_pages->count || count > vma->native_pages->count - first)
        return -EINVAL;
    struct mapped_page *entries = &vma->native_pages->pages[first];
    for (unsigned long i = 0; i < count; ++i)
        if (entries[i].phys) return -EBUSY;
    for (unsigned long i = 0; i < count; ++i)
        entries[i].phys = (pfn + i) << PAGE_SHIFT;
    vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
    return 0;
}
EXPORT_SYMBOL(remap_pfn_range);

int vm_insert_page(struct vm_area_struct *vma, unsigned long addr, struct page *page)
{
    if (!valid_address(vma, addr)) return -EFAULT;
    if (!page || !page->head || (vma->vm_flags & VM_PFNMAP)) return -EINVAL;
    phys_addr_t phys = page_to_phys(page);
    if (!phys || (phys & (PAGE_SIZE - 1))) return -EINVAL;
    if (vma->native_fault) {
        struct vm_fault *vmf = vma->native_fault;
        if (vmf->address != addr || !(vma->vm_flags & VM_MIXEDMAP)) return -EINVAL;
        if (vmf->page || vmf->native_phys) return -EBUSY;
        if (!get_page_unless_zero(page)) return -EINVAL;
        vmf->page = page;
        return 0;
    }
    int ret = allocate_backing(vma);
    if (ret) return ret;
    unsigned long first = (addr - vma->vm_start) >> PAGE_SHIFT;
    if (first >= vma->native_pages->count) return -EINVAL;
    struct mapped_page *entry = &vma->native_pages->pages[first];
    if (entry->phys) return -EBUSY;
    if (!get_page_unless_zero(page)) return -EINVAL;
    *entry = (struct mapped_page){.page = page, .phys = phys};
    vm_flags_set(vma, VM_MIXEDMAP);
    return 0;
}
EXPORT_SYMBOL(vm_insert_page);

static int map_pages(struct vm_area_struct *vma, struct page **pages, unsigned long num,
                     unsigned long first)
{
    unsigned long count = vma_pages(vma);
    if (first >= num || count > num - first) return -ENXIO;
    for (unsigned long i = 0; i < count; ++i) {
        int ret = vm_insert_page(vma, vma->vm_start + (i << PAGE_SHIFT), pages[first + i]);
        if (ret) return ret;
    }
    return 0;
}

int vm_map_pages(struct vm_area_struct *vma, struct page **pages, unsigned long num)
{
    return map_pages(vma, pages, num, vma->vm_pgoff);
}
EXPORT_SYMBOL(vm_map_pages);

int vm_map_pages_zero(struct vm_area_struct *vma, struct page **pages, unsigned long num)
{
    return map_pages(vma, pages, num, 0);
}
EXPORT_SYMBOL(vm_map_pages_zero);

vm_fault_t vmf_insert_pfn(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn)
{
    struct vm_fault *vmf = vma->native_fault;
    if (!vmf || vmf->address != addr || !valid_address(vma, addr) ||
        !(vma->vm_flags & (VM_PFNMAP | VM_MIXEDMAP)) || !pfn ||
        pfn > (UINT64_MAX >> PAGE_SHIFT) || vmf->page || vmf->native_phys)
        return VM_FAULT_SIGBUS;
    vmf->native_phys = pfn << PAGE_SHIFT;
    return VM_FAULT_NOPAGE;
}
EXPORT_SYMBOL(vmf_insert_pfn);

vm_fault_t vmf_insert_page(struct vm_area_struct *vma, unsigned long addr, struct page *page)
{
    int ret = vm_insert_page(vma, addr, page);
    if (ret == -ENOMEM) return VM_FAULT_OOM;
    return ret && ret != -EBUSY ? VM_FAULT_SIGBUS : VM_FAULT_NOPAGE;
}
EXPORT_SYMBOL(vmf_insert_page);

/** @copydoc device_vma_fault */
int device_vma_fault(struct task_vma *vma, uint64_t address, bool write)
{
    struct vm_area_struct view = device_vma_view(vma);
    if (!view.vm_ops || !view.vm_ops->fault || address < view.vm_start || address >= view.vm_end)
        return -EFAULT;
    unsigned long page = address & PAGE_MASK;
    unsigned long index = (vma->device_map_offset + page - view.vm_start) >> PAGE_SHIFT;
    struct mapped_page *entry = NULL;
    if (view.native_pages) {
        if (index >= view.native_pages->count) return -EFAULT;
        entry = &view.native_pages->pages[index];
    }
    struct vm_fault vmf = {
        .vma = &view, .address = page, .real_address = address, .gfp_mask = GFP_KERNEL,
        .pgoff = view.vm_pgoff + ((page - view.vm_start) >> PAGE_SHIFT),
        .flags = FAULT_FLAG_USER | (write ? FAULT_FLAG_WRITE : 0),
    };
    view.native_fault = &vmf;
    vm_fault_t result = view.vm_ops->fault(&vmf);
    vma->device_private_data = view.vm_private_data;
    int ret = -EFAULT;
    if (result & VM_FAULT_OOM) ret = -ENOMEM;
    else if (!(result & ~(VM_FAULT_MAJOR | VM_FAULT_NOPAGE))) {
        phys_addr_t phys = vmf.page && vmf.page->head ? page_to_phys(vmf.page) : vmf.native_phys;
        if (!entry) {
            /* A provider may own its own page table, e.g. revocable GPU
             * mappings. Its fault callback must return the admitted PFN. */
            if (phys && phys == device_mapping_physical(view.native_mapping, index << PAGE_SHIFT))
                ret = 0;
        } else if (phys && !(phys & (PAGE_SIZE - 1))) {
            if (entry->page) put_page(entry->page);
            *entry = (struct mapped_page){.page = vmf.page, .phys = phys};
            return 0;
        }
    }
    if (vmf.page) put_page(vmf.page);
    return ret;
}
