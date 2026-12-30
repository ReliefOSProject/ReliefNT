/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/vmalloc.h>
#include <linux/export.h>
#include <linux/errno.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <reliefnt/smp.h>

struct vmap_area {
    struct rb_node rb_node;
    unsigned long va_start, va_end;
    struct vm_struct vm;
};

static struct rb_root vmap_area_root = RB_ROOT;
static DEFINE_SPINLOCK(vmap_area_lock);

bool is_vmalloc_addr(const void *addr)
{
    return (unsigned long)addr >= VMALLOC_START && (unsigned long)addr <= VMALLOC_END;
}
EXPORT_SYMBOL(is_vmalloc_addr);

/* The guard belongs to the reservation and never appears in page lookups. */
static struct vmap_area *find_area(unsigned long address)
{
    struct rb_node *node = vmap_area_root.rb_node;
    while (node) {
        struct vmap_area *area = rb_entry(node, struct vmap_area, rb_node);
        if (address < area->va_start) node = node->rb_left;
        else if (address >= area->va_end) node = node->rb_right;
        else if ((address - area->va_start) >> PAGE_SHIFT >= area->vm.nr_pages) return NULL;
        else return area;
    }
    return NULL;
}

/** @brief Resolve a kernel virtual alias to the original page. The caller owns its lifetime. */
struct page *vmalloc_to_page(const void *addr)
{
    if (!is_vmalloc_addr(addr)) return NULL;
    unsigned long flags, address = (unsigned long)addr;
    spin_lock_irqsave(&vmap_area_lock, flags);
    struct vmap_area *area = find_area(address);
    struct page *page = area && !(area->vm.flags & VM_UNINITIALIZED) ?
        area->vm.pages[(address - area->va_start) >> PAGE_SHIFT] : NULL;
    spin_unlock_irqrestore(&vmap_area_lock, flags);
    return page;
}
EXPORT_SYMBOL(vmalloc_to_page);

unsigned long vmalloc_to_pfn(const void *addr)
{
    struct page *page = vmalloc_to_page(addr);
    return page ? page_to_pfn(page) : 0;
}
EXPORT_SYMBOL(vmalloc_to_pfn);

static bool reserve_area(struct vmap_area *area)
{
    unsigned long size = area->vm.size, start = VMALLOC_START;
    struct rb_node *parent = NULL, **link = &vmap_area_root.rb_node;
    for (struct rb_node *node = rb_first(&vmap_area_root); node; node = rb_next(node)) {
        struct vmap_area *cur = rb_entry(node, struct vmap_area, rb_node);
        if (cur->va_start - start >= size) break;
        start = cur->va_end;
    }
    if (size > VMALLOC_END + 1 - start) return false;
    while (*link) {
        struct vmap_area *cur = rb_entry(*link, struct vmap_area, rb_node);
        parent = *link;
        link = start < cur->va_start ? &parent->rb_left : &parent->rb_right;
    }
    area->va_start = start;
    area->va_end = start + size;
    area->vm.addr = (void *)start;
    rb_link_node(&area->rb_node, parent, link);
    rb_insert_color(&area->rb_node, &vmap_area_root);
    return true;
}

/** @brief Map page descriptors into one guarded kernel range. The caller keeps the
 * pages pinned unless VM_MAP_PUT_PAGES transfers the page array and references.
 */
void *vmap(struct page **pages, unsigned int count, unsigned long flags, pgprot_t prot)
{
    unsigned long bytes = (unsigned long)count << PAGE_SHIFT;
    if (!pages || !count || bytes > VMALLOC_END + 1 - VMALLOC_START) return NULL;
    struct vmap_area *area = kzalloc(sizeof(*area), GFP_KERNEL);
    if (!area) return NULL;
    struct vm_struct *vm = &area->vm;
    vm->size = bytes + ((flags & VM_NO_GUARD) ? 0 : PAGE_SIZE);
    vm->flags = flags | VM_UNINITIALIZED;
    vm->nr_pages = count;
    vm->pages = flags & VM_MAP_PUT_PAGES ? pages :
        kmemdup(pages, count * sizeof(*pages), GFP_KERNEL);
    if (!vm->pages) goto fail;
    unsigned long irq;
    spin_lock_irqsave(&vmap_area_lock, irq);
    bool ok = reserve_area(area);
    spin_unlock_irqrestore(&vmap_area_lock, irq);
    if (!ok) goto fail;
    int ret = vmap_pages_range_noflush(area->va_start, area->va_start + bytes,
                                        prot, vm->pages, PAGE_SHIFT);
    if (!ret) smp_flush_user_tlb();
    spin_lock_irqsave(&vmap_area_lock, irq);
    if (ret) rb_erase(&area->rb_node, &vmap_area_root);
    else vm->flags &= ~VM_UNINITIALIZED;
    spin_unlock_irqrestore(&vmap_area_lock, irq);
    if (!ret) return vm->addr;
fail:
    if (!(flags & VM_MAP_PUT_PAGES)) kfree(vm->pages);
    kfree(area);
    return NULL;
}
EXPORT_SYMBOL(vmap);

static void remove_area(const void *addr)
{
    if (!is_vmalloc_addr(addr) || ((unsigned long)addr & ~PAGE_MASK)) return;
    unsigned long irq;
    spin_lock_irqsave(&vmap_area_lock, irq);
    struct vmap_area *area = find_area((unsigned long)addr);
    if (!area || area->vm.addr != addr || (area->vm.flags & VM_UNINITIALIZED)) {
        spin_unlock_irqrestore(&vmap_area_lock, irq);
        return;
    }
    struct vm_struct *vm = &area->vm;
    vm->flags |= VM_UNINITIALIZED;
    spin_unlock_irqrestore(&vmap_area_lock, irq);
    /* Do not recycle the virtual range before every CPU has dropped its TLB entries. */
    vunmap_range(area->va_start, area->va_start + ((unsigned long)vm->nr_pages << PAGE_SHIFT));
    spin_lock_irqsave(&vmap_area_lock, irq);
    rb_erase(&area->rb_node, &vmap_area_root);
    spin_unlock_irqrestore(&vmap_area_lock, irq);
    if (vm->flags & VM_MAP_PUT_PAGES)
        for (unsigned int i = 0; i < vm->nr_pages; ++i) put_page(vm->pages[i]);
    kfree(vm->pages);
    kfree(area);
}

void vunmap(const void *addr)
{
    remove_area(addr);
}
EXPORT_SYMBOL(vunmap);

void vfree(const void *addr)
{
    remove_area(addr);
}
EXPORT_SYMBOL(vfree);

static void *vmalloc_pages(unsigned long size, gfp_t gfp, unsigned long flags)
{
    if (!size || size > VMALLOC_END + 1 - VMALLOC_START - PAGE_SIZE) return NULL;
    unsigned int count = PAGE_ALIGN(size) >> PAGE_SHIFT;
    struct page **pages = kmalloc_array(count, sizeof(*pages), GFP_KERNEL);
    if (!pages) return NULL;
    unsigned int n = 0;
    while (n < count) {
        unsigned int order = 0;
        while (order < 5 && (2U << order) <= count - n) ++order;
        struct page *head;
        while (!(head = alloc_pages(gfp | __GFP_COMP, order))) {
            if (!order) goto fail;
            --order;
        }
        for (unsigned int i = 0; i < (1U << order); ++i) {
            if (i) get_page(head);
            pages[n++] = nth_page(head, i);
        }
    }
    void *base = vmap(pages, count, flags | VM_ALLOC | VM_MAP_PUT_PAGES, PAGE_KERNEL);
    if (base) return base;
fail:
    while (n) put_page(pages[--n]);
    kfree(pages);
    return NULL;
}

void *__vmalloc_noprof(unsigned long size, gfp_t gfp)
{
    return vmalloc_pages(size, gfp, 0);
}
EXPORT_SYMBOL(__vmalloc_noprof);

void *vmalloc_noprof(unsigned long size)
{
    return vmalloc_pages(size, GFP_KERNEL, 0);
}
EXPORT_SYMBOL(vmalloc_noprof);

void *vzalloc_noprof(unsigned long size)
{
    return vmalloc_pages(size, GFP_KERNEL | __GFP_ZERO, 0);
}
EXPORT_SYMBOL(vzalloc_noprof);

void *vmalloc_node_noprof(unsigned long size, int node)
{
    (void)node;
    return vmalloc(size);
}
EXPORT_SYMBOL(vmalloc_node_noprof);

void *vzalloc_node_noprof(unsigned long size, int node)
{
    (void)node;
    return vzalloc(size);
}
EXPORT_SYMBOL(vzalloc_node_noprof);

void *vmalloc_user_noprof(unsigned long size)
{
    return vmalloc_pages(size, GFP_KERNEL | __GFP_ZERO, VM_USERMAP);
}
EXPORT_SYMBOL(vmalloc_user_noprof);

void *vmalloc_32_noprof(unsigned long size)
{
    return vmalloc_pages(size, GFP_KERNEL | GFP_DMA32, 0);
}
EXPORT_SYMBOL(vmalloc_32_noprof);

void *vmalloc_32_user_noprof(unsigned long size)
{
    return vmalloc_pages(size, GFP_KERNEL | __GFP_ZERO | GFP_DMA32, VM_USERMAP);
}
EXPORT_SYMBOL(vmalloc_32_user_noprof);

void *vcalloc_noprof(size_t n, size_t size)
{
    if (!size || n > SIZE_MAX / size) return NULL;
    return vzalloc(n * size);
}
EXPORT_SYMBOL(vcalloc_noprof);

void *__kvmalloc_node_noprof(size_t size, gfp_t gfp, int node)
{
    (void)node;
    void *p = kmalloc(size, gfp);
    if (p || size <= PAGE_SIZE || !(gfp & __GFP_DIRECT_RECLAIM)) return p;
    return __vmalloc(size, gfp);
}
EXPORT_SYMBOL(__kvmalloc_node_noprof);

void kvfree(const void *p)
{
    if (is_vmalloc_addr(p)) vfree(p);
    else kfree(p);
}
EXPORT_SYMBOL(kvfree);

/** @brief Userspace may only see explicitly shared, zero-initialized allocations. */
int remap_vmalloc_range(struct vm_area_struct *vma, void *addr, unsigned long pgoff)
{
    if (!addr || ((unsigned long)addr & ~PAGE_MASK)) return -EINVAL;
    unsigned long irq;
    spin_lock_irqsave(&vmap_area_lock, irq);
    struct vmap_area *area = find_area((unsigned long)addr);
    if (!area || !(area->vm.flags & VM_USERMAP) || (area->vm.flags & VM_UNINITIALIZED)) {
        spin_unlock_irqrestore(&vmap_area_lock, irq);
        return -EINVAL;
    }
    unsigned long index = ((unsigned long)addr - area->va_start) >> PAGE_SHIFT;
    unsigned long count = area->vm.nr_pages - index;
    struct page **pages = area->vm.pages + index;
    spin_unlock_irqrestore(&vmap_area_lock, irq);
    if (pgoff >= count || vma_pages(vma) > count - pgoff) return -EINVAL;
    int ret = vm_map_pages_zero(vma, pages + pgoff, count - pgoff);
    if (!ret) vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
    return ret;
}
EXPORT_SYMBOL(remap_vmalloc_range);
