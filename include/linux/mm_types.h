/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_MM_TYPES_H
#define RELIEFNT_LINUX_MM_TYPES_H
#include <linux/types.h>
#include <linux/refcount.h>
typedef u64 pgd_t;

/** @brief Process address space. The architecture owns the page-table root. */
struct mm_struct {
    pgd_t *pgd;
    u64 cr3;
    u64 user_page_count;
};

typedef unsigned int vm_fault_t;
typedef unsigned long pgoff_t;
typedef unsigned long pgprot_t;
enum vm_fault_reason {
    VM_FAULT_OOM = 0x1, VM_FAULT_SIGBUS = 0x2, VM_FAULT_MAJOR = 0x4,
    VM_FAULT_HWPOISON = 0x10, VM_FAULT_HWPOISON_LARGE = 0x20,
    VM_FAULT_SIGSEGV = 0x40, VM_FAULT_NOPAGE = 0x100, VM_FAULT_LOCKED = 0x200,
    VM_FAULT_RETRY = 0x400, VM_FAULT_FALLBACK = 0x800, VM_FAULT_DONE_COW = 0x1000,
    VM_FAULT_NEEDDSYNC = 0x2000, VM_FAULT_COMPLETED = 0x4000,
};
#define VM_FAULT_ERROR (VM_FAULT_OOM | VM_FAULT_SIGBUS | VM_FAULT_SIGSEGV | \
                        VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE | VM_FAULT_FALLBACK)
enum fault_flag {
    FAULT_FLAG_WRITE = 1 << 0, FAULT_FLAG_MKWRITE = 1 << 1,
    FAULT_FLAG_ALLOW_RETRY = 1 << 2, FAULT_FLAG_RETRY_NOWAIT = 1 << 3,
    FAULT_FLAG_KILLABLE = 1 << 4, FAULT_FLAG_TRIED = 1 << 5,
    FAULT_FLAG_USER = 1 << 6, FAULT_FLAG_REMOTE = 1 << 7, FAULT_FLAG_INSTRUCTION = 1 << 8,
};
#ifndef PAGE_SHIFT
#define PAGE_SHIFT 12
#endif
#ifndef PAGE_SIZE
#define PAGE_SIZE 4096ULL
#endif
#ifndef PAGE_MASK
#define PAGE_MASK (~(PAGE_SIZE - 1))
#endif

/* A managed run has one descriptor per PFN and a shared head reference.
 * A native synchronous vector may instead borrow a direct mapping by
 * initializing only virtual. Borrowed descriptors cannot be pinned. */
struct page {
    void *virtual;
    struct page *head;
    phys_addr_t phys;
    unsigned long flags;
    refcount_t _refcount;
    unsigned int order;
    void (*release)(struct page *head);
};
static inline void *page_address(const struct page *page) { return page->virtual; }
static inline struct page *compound_head(struct page *page) { return page->head ? page->head : page; }
static inline unsigned int compound_order(const struct page *page) { return page->order; }
static inline struct page *nth_page(struct page *page, unsigned long n) { return page + n; }
static inline int page_count(struct page *page) { return refcount_read(&compound_head(page)->_refcount); }
static inline bool get_page_unless_zero(struct page *page)
{
    return refcount_inc_not_zero(&compound_head(page)->_refcount);
}
static inline void get_page(struct page *page)
{
    if (page->head) refcount_inc(&page->head->_refcount);
}
static inline void put_page(struct page *page)
{
    struct page *head = page->head;
    if (head && refcount_dec_and_test(&head->_refcount)) head->release(head);
}
static inline bool page_range_valid(const struct page *page, unsigned int offset, unsigned int size)
{
    if (!page || !page->virtual) return false;
    if (!page->head) return (uintptr_t)page->virtual <= UINTPTR_MAX - (uint64_t)offset - size;
    unsigned long index = page - page->head;
    unsigned long count = 1UL << page->head->order;
    return index < count && (uint64_t)offset + size <= (count - index) * PAGE_SIZE;
}
phys_addr_t page_to_phys(const struct page *page);
static inline unsigned long page_to_pfn(const struct page *page) { return page_to_phys(page) >> PAGE_SHIFT; }
#endif
