/* Page-owned, zero-on-allocation small-object heap. */
#include <reliefnt/lock.h>
#include <reliefnt/mm.h>
#include <reliefnt/memcg.h>
#include <reliefnt/heap.h>
#include "heap_internal.h"

#define SLAB_PAGE_SIZE 4096u
#define SLAB_CLASS_COUNT 8u
#define SLAB_BITMAP_WORDS 4u

/** Metadata lives before, and separately from, all slot payloads. */
struct slab_page {
    struct heap_tree_node tree;
    struct slab_page *partial_prev;
    struct slab_page *partial_next;
    uint64_t phys;
    uint64_t used[SLAB_BITMAP_WORDS];
    uint64_t charged[SLAB_BITMAP_WORDS];
    uint16_t class_index;
    uint16_t slot_count;
    uint16_t active;
};

#define SLAB_DATA_OFFSET ((sizeof(struct slab_page) + 15u) & ~(size_t)15u)
_Static_assert(SLAB_DATA_OFFSET < SLAB_PAGE_SIZE, "slab metadata must fit in one page");
_Static_assert((SLAB_PAGE_SIZE - SLAB_DATA_OFFSET) / 16u <= SLAB_BITMAP_WORDS * 64u,
               "slab bitmap must represent every slot");
static const uint16_t slab_sizes[SLAB_CLASS_COUNT] = {16, 32, 64, 128, 256, 512, 1024, 2048};
static struct kernel_spinlock slab_lock = KERNEL_SPINLOCK_INIT;
static struct heap_tree_node *slab_pages;
static struct slab_page *partial[SLAB_CLASS_COUNT];

#ifdef RELIEFNT_HEAP_PROBE
/** @brief Observe bitmap search work in the host fixture, without reentering the heap. */
extern void kernel_heap_test_probe(void);
#define HEAP_PROBE() kernel_heap_test_probe()
#else
#define HEAP_PROBE() ((void)0)
#endif

/** @brief Find the smallest fitting size class. @param size Nonzero requested bytes.
 * @return Class index, or SLAB_CLASS_COUNT for an unsupported size.
 */
static unsigned size_class(size_t size)
{
    for (unsigned i = 0; i < SLAB_CLASS_COUNT; ++i)
        if (size <= slab_sizes[i]) return i;
    return SLAB_CLASS_COUNT;
}

uint64_t kernel_heap_small_page_bound(size_t size, uint64_t count)
{
    unsigned c = size_class(size);
    if (!size || c == SLAB_CLASS_COUNT) return UINT64_MAX;
    uint64_t slots = (SLAB_PAGE_SIZE - SLAB_DATA_OFFSET) / slab_sizes[c];
    return count / slots + (count % slots != 0);
}

/** @brief Publish a nonfull page to its class. @param page Owned page under slab_lock. */
static void partial_add(struct slab_page *page)
{
    unsigned c = page->class_index;
    page->partial_prev = NULL;
    page->partial_next = partial[c];
    if (partial[c]) partial[c]->partial_prev = page;
    partial[c] = page;
}

/** @brief Remove a nonfull page from its class. @param page Linked page under slab_lock. */
static void partial_remove(struct slab_page *page)
{
    if (page->partial_prev) page->partial_prev->partial_next = page->partial_next;
    else partial[page->class_index] = page->partial_next;
    if (page->partial_next) page->partial_next->partial_prev = page->partial_prev;
    page->partial_prev = page->partial_next = NULL;
}

/** @brief Reserve a free slot while excluding page release.
 * @param page Nonfull owned slab under slab_lock. @return Reserved but not yet cleared payload.
 */
static void *reserve_slot(struct slab_page *page, bool charged)
{
    for (unsigned word = 0; word * 64u < page->slot_count; ++word) {
        HEAP_PROBE();
        unsigned remaining = page->slot_count - word * 64u;
        uint64_t free = ~page->used[word];
        if (remaining < 64u) free &= (UINT64_C(1) << remaining) - 1u;
        if (!free) continue;
        unsigned bit_index = (unsigned)__builtin_ctzll(free);
        uint64_t bit = UINT64_C(1) << bit_index;
        page->used[word] |= bit;
        if (charged) page->charged[word] |= bit;
        if (++page->active == page->slot_count) partial_remove(page);
        size_t index = word * 64u + bit_index;
        return (uint8_t *)page + SLAB_DATA_OFFSET + index * slab_sizes[page->class_index];
    }
    return NULL;
}

/** @brief Reserve and clear a size-class slot.
 * @param size Requested bytes from 1 through 2048. @return Zeroed payload or NULL.
 * Allocates, releases and clears pages outside slab_lock; reserved slots pin their page.
 */
void *slab_alloc_zero(size_t size, bool accounted)
{
    unsigned c = size_class(size + (accounted ? SLAB_CHARGE_HEADER : 0));
    uint64_t flags, phys = 0;
    struct slab_page *fresh = NULL, *page;
    void *result = NULL;
    if (!size || c == SLAB_CLASS_COUNT) return NULL;
    uintptr_t charge = 0;
    if (accounted && cgroup2_memory_charge_slab &&
        !cgroup2_memory_charge_slab(slab_sizes[c], &charge)) return NULL;

    kernel_spin_lock_irqsave(&slab_lock, &flags);
    page = partial[c];
    if (page) result = reserve_slot(page, charge != 0);
    kernel_spin_unlock_irqrestore(&slab_lock, flags);
    if (result) goto clear;

    phys = mm_alloc_pages(1);
    if (phys) {
        fresh = mm_phys_to_virt(phys);
        if (!fresh || ((uintptr_t)fresh & (SLAB_PAGE_SIZE - 1u))) {
            mm_free_pages(phys, 1);
            fresh = NULL;
            phys = 0;
        } else {
            fresh->tree.left = fresh->tree.right = NULL;
            fresh->tree.height = 1;
            fresh->partial_prev = fresh->partial_next = NULL;
            fresh->phys = phys;
            for (unsigned i = 0; i < SLAB_BITMAP_WORDS; ++i)
                fresh->used[i] = fresh->charged[i] = 0;
            fresh->class_index = (uint16_t)c;
            fresh->slot_count = (uint16_t)((SLAB_PAGE_SIZE - SLAB_DATA_OFFSET) / slab_sizes[c]);
            fresh->active = 0;
        }
    }

    /* A competing allocator may have published a usable slab while PMM ran. */
    kernel_spin_lock_irqsave(&slab_lock, &flags);
    page = partial[c];
    if (!page && fresh) {
        page = fresh;
        fresh = NULL;
        slab_pages = heap_tree_insert(slab_pages, &page->tree);
        partial_add(page);
    }
    if (page) result = reserve_slot(page, charge != 0);
    kernel_spin_unlock_irqrestore(&slab_lock, flags);
    if (fresh) mm_free_pages(phys, 1);
    if (!result) {
        if (charge) cgroup2_memory_uncharge_slab(charge, slab_sizes[c]);
        return NULL;
    }
clear:
    __builtin_memset(result, 0, slab_sizes[c]);
    if (!charge) return result;
    *(uintptr_t *)result = charge;
    return (uint8_t *)result + SLAB_CHARGE_HEADER;
}

/** @brief Consume a pointer in an owned slab, rejecting invalid or duplicate slots.
 * @param memory Arbitrary candidate address. @return True for every address in an owned slab.
 * Empty pages are unlinked under slab_lock and returned to PMM after unlocking.
 */
bool slab_free(void *memory)
{
    uintptr_t address = (uintptr_t)memory;
    uintptr_t base = address & ~(uintptr_t)(SLAB_PAGE_SIZE - 1u);
    uint64_t flags, phys = 0;
    uintptr_t charge = 0;
    kernel_spin_lock_irqsave(&slab_lock, &flags);
    struct slab_page *page = (struct slab_page *)heap_tree_find(slab_pages, base);
    if (!page) {
        kernel_spin_unlock_irqrestore(&slab_lock, flags);
        return false;
    }
    size_t offset = (size_t)(address - base);
    size_t unit = slab_sizes[page->class_index];
    if (offset >= SLAB_DATA_OFFSET) {
        offset -= SLAB_DATA_OFFSET;
        unsigned index = (unsigned)(offset / unit);
        if (index < page->slot_count) {
            unsigned word = index / 64u;
            uint64_t bit = UINT64_C(1) << (index % 64u);
            bool charged = (page->charged[word] & bit) != 0;
            if ((page->used[word] & bit) && offset % unit == (charged ? SLAB_CHARGE_HEADER : 0)) {
                bool was_full = page->active == page->slot_count;
                if (charged) charge = *(const uintptr_t *)(address - SLAB_CHARGE_HEADER);
                page->used[word] &= ~bit;
                page->charged[word] &= ~bit;
                --page->active;
                if (!page->active) {
                    if (!was_full) partial_remove(page);
                    slab_pages = heap_tree_remove(slab_pages, base);
                    phys = page->phys;
                } else if (was_full) partial_add(page);
            }
        }
    }
    kernel_spin_unlock_irqrestore(&slab_lock, flags);
    if (charge) cgroup2_memory_uncharge_slab(charge, unit);
    if (phys) mm_free_pages(phys, 1);
    return true;
}
