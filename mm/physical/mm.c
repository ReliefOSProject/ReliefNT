/* IRQ-safe physical allocation over bootstrap-reserved sparse RAM metadata. */
#include "metadata_internal.h"
#include <reliefnt/console.h>
#include <reliefnt/export.h>
#include <reliefnt/lock.h>
#include <reliefnt/memcg.h>
#include <reliefnt/mm.h>
#include <reliefnt/panic.h>
#include <reliefnt/paging.h>
#include <reliefnt/proc_stats.h>
#include <linux/errno.h>

#define MM_REF_PINNED UINT32_MAX

/** @brief Upper-bound hint for a zone's highest potentially free page. */
struct mm_hint {
    struct mm_page_section *section; /**< Section at or immediately above pfn. */
    uint64_t pfn;                    /**< Highest candidate page frame. */
};

static struct mm_metadata memory;
static const struct mm_topology *trusted_topology;
static struct mm_hint low_hint, high_hint;
/* Each entry bounds the highest possible last PFN for exactly that many
 * contiguous pages. A null section means that no bound has been proved. */
#define MM_RUN_HINT_MAX 64u
static struct mm_hint run_hints[MM_RUN_HINT_MAX + 1];
static uint64_t free_page_count, total_kib, emergency_reserve_pages;
static uint64_t proc_allocated, proc_freed, proc_faults;
static uint64_t lazy_free_pages;
static bool runtime_ready;
static struct kernel_spinlock mm_lock = KERNEL_SPINLOCK_INIT;

#ifdef RELIEFNT_PMM_PROBE
/** @brief Observe a locked scan step in host tests, without reentering the allocator. */
extern void mm_test_scan_probe(void);
#define MM_SCAN_PROBE() mm_test_scan_probe()
#else
#define MM_SCAN_PROBE() ((void)0)
#endif

/**
 * @brief Raise the appropriate free-page hint to include one available PFN.
 * @param section Section containing pfn.
 * @param pfn Newly free physical page frame.
 * Caller owns initialization or holds the IRQ-safe allocator lock.
 */
static void note_free(struct mm_page_section *section, uint64_t pfn)
{
    struct mm_hint *hint = pfn < MM_DMA32_PFN ? &low_hint : &high_hint;
    if (!hint->section || pfn > hint->pfn) *hint = (struct mm_hint){section, pfn};
}

/** @brief Reopen candidate runs containing the newly freed frame.
 * @param section Section containing the released PFN, with its free bit set.
 * @param pfn Frame released under mm_lock.
 *
 * Two occupied bits bracketing the release in the same word bound the
 * largest new run. At a word or section edge assume every size is possible.
 * A new N-page run can end at most N-1 frames above the released frame.
 * Only move the bounds upwards here. The bitmap remains authoritative.
 */
static void note_run_free(struct mm_page_section *section, uint64_t pfn)
{
    unsigned offset = (unsigned)(pfn - section->first_pfn);
    unsigned word = offset / 64u, bit = offset % 64u;
    uint64_t busy = ~section->free[word];
    unsigned valid = section->pages - word * 64u;
    if (valid < 64u) busy &= (1ULL << valid) - 1;
    uint64_t below = busy << (63u - bit), above = busy >> bit;
    unsigned limit = MM_RUN_HINT_MAX;
    if (below && above)
        limit = (unsigned)(__builtin_clzll(below) + __builtin_ctzll(above)) - 1u;
    if (limit < 2) return;
    while (section->next && section->next->first_pfn <= pfn + limit - 1)
        section = section->next;
    for (unsigned size = 2; size <= limit; ++size) {
        struct mm_hint *hint = &run_hints[size];
        uint64_t last = pfn + size - 1;
        if (hint->section && hint->pfn < last) *hint = (struct mm_hint){section, last};
    }
}

/**
 * @brief Initialize zone hints from the highest seeded bits in each section.
 * Caller owns unpublished metadata; no allocation or lock is needed.
 */
static void initialize_hints(void)
{
    low_hint = (struct mm_hint){0}; high_hint = (struct mm_hint){0};
    __builtin_memset(run_hints, 0, sizeof(run_hints));
    for (struct mm_page_section *s = memory.first; s; s = s->next) {
        for (unsigned word = 0; word < MM_METADATA_WORDS; ++word) {
            uint64_t bits = s->free[word];
            if (!bits) continue;
            uint64_t pfn = s->first_pfn + word * 64u + 63u - (unsigned)__builtin_clzll(bits);
            note_free(s, pfn);
            /* A word can straddle the DMA32 boundary. */
            if (pfn >= MM_DMA32_PFN && s->first_pfn + word * 64u < MM_DMA32_PFN) {
                unsigned low_bits = (unsigned)(MM_DMA32_PFN - (s->first_pfn + word * 64u));
                uint64_t low = bits & ((1ULL << low_bits) - 1);
                if (low) note_free(s, s->first_pfn + word * 64u + 63u - (unsigned)__builtin_clzll(low));
            }
        }
    }
}

/**
 * @brief Publish sparse runtime metadata after all bootstrap reservations finish.
 * @param topology Current published bootstrap view; borrowed and mutable by bootstrap.
 * @return 0 or negative errno. BSP only, interrupts disabled, before other PMM users;
 * failed reservations remain bootstrap-owned and no free pool is published.
 */
int mm_runtime_init(const struct mm_topology *topology)
{
    if (runtime_ready) return -EBUSY;
    struct mm_metadata prepared;
    int rc = mm_metadata_prepare(topology, &prepared);
    if (rc) return rc;
    kernel_spin_init(&mm_lock);
    proc_allocated = proc_freed = proc_faults = 0;
    memory = prepared;
    free_page_count = prepared.free_pages;
    total_kib = prepared.free_pages * (MM_PHYS_PAGE_SIZE / 1024);
    /* Very small test/boot pools cannot dedicate 64 pages; keep one quarter
     * of their allocatable budget instead, up to the normal 64-page reserve. */
    emergency_reserve_pages = prepared.free_pages / 4;
    if (emergency_reserve_pages > 64) emergency_reserve_pages = 64;
    initialize_hints();
    mm_bootstrap_finish();
    trusted_topology = topology;
    runtime_ready = true;
    return 0;
}

/**
 * @brief Prepare the real boot topology and publish the physical page allocator.
 * @param boot Borrowed handoff and its reachable map, valid until prepare returns.
 * BSP only after the initial shared map and framebuffer are ready; no PMM recursion.
 * An invalid map or exhausted metadata halts boot instead of inventing RAM.
 */
void mm_init(const struct boot_info *boot)
{
    const struct mm_topology *topology = mm_bootstrap_topology();
    int rc = 0;
    if (!topology) {
        rc = mm_bootstrap_prepare(boot, paging_physical_bits());
        if (!rc) topology = mm_bootstrap_topology();
    }
    if (!rc) rc = mm_runtime_init(topology);
    if (rc) {
        console_fatal("[reliefnt] physical memory initialization failed rc=%d\n", rc);
        panic("Physical memory initialization failed");
    }
    console_info("[reliefnt] mm initialized usable=%llu KiB mapped_ram=%llu KiB\n",
                 (unsigned long long)total_kib,
                 (unsigned long long)(memory.mapped_ram_pages * (MM_PHYS_PAGE_SIZE / 1024)));
    paging_mmio_allocator_ready();
}

/** @brief Report initial allocatable capacity in KiB. @return Initial pool size; no ownership change. */
uint64_t mm_total_memory_kib(void) { return total_kib; }

/** @brief Report the pool's protected emergency budget in pages.
 * @return Immutable reserve after initialization, or zero beforehand.
 */
uint64_t mm_emergency_reserve_pages(void) { return emergency_reserve_pages; }

/**
 * @brief Snapshot unallocated physical page-pool capacity under the MM lock.
 * @return Free physical page KiB, excluding cached/heap allocations; IRQ-safe.
 */
uint64_t mm_free_memory_kib(void)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    uint64_t result = free_page_count * (MM_PHYS_PAGE_SIZE / 1024);
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
    return result;
}

/**
 * @brief Translate a mapped physical byte through the supervisor direct map.
 * @param phys Physical byte address.
 * @return Borrowed kernel alias, or NULL outside the installed map.
 */
void *mm_phys_to_virt(uint64_t phys) { return paging_kernel_direct_map(phys); }

/**
 * @brief Translate a direct-map or supervisor kernel-hole pointer to physical.
 * @param address Borrowed pointer in one of the supported kernel mappings.
 * @return Physical byte address or zero outside the kernel hole or actual
 * direct-map coverage; no ownership transfer.
 */
uint64_t mm_virt_to_phys(const void *address)
{
    uint64_t value = (uint64_t)(uintptr_t)address;
    if (value >= RELIEFNT_KERNEL_HOLE_START && value < RELIEFNT_KERNEL_HOLE_END) return value;
    if (value < RELIEFNT_KERNEL_DIRECT_MAP_BASE ||
        value - RELIEFNT_KERNEL_DIRECT_MAP_BASE >= RELIEFNT_KERNEL_DIRECT_MAP_SIZE) return 0;
    uint64_t physical = value - RELIEFNT_KERNEL_DIRECT_MAP_BASE;
    return paging_kernel_direct_map_range(physical, 1) ? physical : 0;
}

/**
 * @brief Check a section-local bitmap bit.
 * @param bits Borrowed section bitmap.
 * @param offset Page offset known to be inside its section.
 * @return True when the page's bit is set; no mutation.
 */
static bool test_bit(const uint64_t *bits, uint64_t offset)
{ return (bits[offset / 64] & (1ULL << (offset % 64))) != 0; }

/**
 * @brief Lower a zone hint covered by a now-occupied run or scanned empty prefix.
 * @param hint Mutable zone hint under the allocator lock.
 * @param first_section Section containing the beginning of the claimed run.
 * @param first Inclusive first PFN with no remaining free page through last.
 * @param last Inclusive last PFN proved unavailable after the claim.
 */
static void lower_hint(struct mm_hint *hint, struct mm_page_section *first_section,
                       uint64_t first, uint64_t last)
{
    if (hint->section && hint->pfn >= first && hint->pfn <= last) {
        hint->section = first_section;
        hint->pfn = first - 1;
    }
}

/**
 * @brief Atomically claim a known free contiguous run, including section crossings.
 * @param first_section Section containing the first PFN.
 * @param first First PFN in the owned run.
 * @param count Nonzero number of pages.
 * Caller holds mm_lock; caller clears pages after releasing it.
 */
static void claim(struct mm_page_section *first_section, uint64_t first, uint32_t count)
{
    struct mm_page_section *s = first_section;
    for (uint64_t pfn = first; pfn < first + count; ++pfn) {
        while (pfn >= s->first_pfn + s->pages) s = s->next;
        uint64_t offset = pfn - s->first_pfn;
        s->free[offset / 64] &= ~(1ULL << (offset % 64));
        s->refs[offset] = 1;
        --s->free_count;
    }
    free_page_count -= count;
    proc_allocated += count;
    lower_hint(&low_hint, first_section, first, first + count - 1);
    lower_hint(&high_hint, first_section, first, first + count - 1);
}

/**
 * @brief Find and claim the highest available run inside an inclusive PFN interval.
 * @param hint Starting upper bound for the region, held under mm_lock.
 * @param minimum Inclusive minimum allowed PFN.
 * @param maximum Inclusive maximum allowed PFN.
 * @param count Requested page count.
 * @param alignment Power-of-two alignment in pages.
 * @return Owned physical base or zero, without clearing; caller holds mm_lock.
 */
static uint64_t scan(struct mm_hint hint, uint64_t minimum, uint64_t maximum, uint32_t count,
                     uint32_t alignment)
{
    if (!hint.section || !count || count > free_page_count || maximum < minimum) return 0;
    /* A masked scan may use a global bound, but cannot lower it. */
    struct mm_hint *bound = count > 1 && count <= MM_RUN_HINT_MAX ? &run_hints[count] : NULL;
    if (bound && bound->section && bound->pfn < hint.pfn) hint = *bound;
    if (hint.pfn > maximum) hint.pfn = maximum;
    uint64_t scanned_top = hint.pfn;
    uint64_t run = 0, previous = UINT64_MAX;
    for (struct mm_page_section *s = hint.section; s; s = s->prev) {
        if (s->first_pfn > hint.pfn) continue;
        uint64_t top = s->first_pfn + s->pages - 1;
        if (top > hint.pfn) top = hint.pfn;
        if (top < minimum) break;
        if (!s->free_count) { run = 0; previous = UINT64_MAX; continue; }
        uint64_t pfn = top;
        for (;;) {
            MM_SCAN_PROBE();
            uint64_t offset = pfn - s->first_pfn;
            /* Count like bits downward from the clipped candidate, stopping
             * at a bitmap or zone boundary. Never count artificial zeros
             * shifted in from outside the word, nor call clz on zero. */
            unsigned width = (unsigned)(offset % 64u) + 1u;
            uint64_t bits = s->free[offset / 64] << (64u - width);
            bool free = (bits >> 63) != 0;
            uint64_t change = free ? ~bits : bits;
            unsigned span = change ? (unsigned)__builtin_clzll(change) : 64u;
            if (span > width) span = width;
            if (span > pfn - minimum + 1) span = (unsigned)(pfn - minimum + 1);
            if (!free || previous != pfn + 1) run = 0;
            if (free) {
                /* A run spanning words or sections keeps its upper endpoint.
                 * Round down only after counting enough pages for the request. */
                uint64_t first = run + span < count ? 0 :
                    (pfn + run + 1 - count) & ~((uint64_t)alignment - 1);
                if (first >= pfn - span + 1) {
                    claim(s, first, count);
                    /* Only a single-page search proves that no smaller
                     * free run remains above the claimed interval. */
                    if (count == 1) {
                        lower_hint(&low_hint, s, first, scanned_top);
                        lower_hint(&high_hint, s, first, scanned_top);
                    } else if (bound && maximum == UINT64_MAX && alignment == 1) {
                        *bound = (struct mm_hint){s, first - 1};
                    }
                    return first * MM_PHYS_PAGE_SIZE;
                }
                run += span;
            }
            pfn -= span - 1u;
            previous = pfn;
            if (pfn == s->first_pfn || pfn == minimum) break;
            --pfn;
        }
        hint.pfn = s->first_pfn ? s->first_pfn - 1 : 0;
    }
    return 0;
}

/**
 * @brief Clear a newly owned page run without holding the allocator lock.
 * @param phys First physical byte of the exclusively claimed run.
 * @param count Number of 4 KiB pages.
 */
static void clear_pages(uint64_t phys, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        __builtin_memset(mm_phys_to_virt(phys + (uint64_t)i * MM_PHYS_PAGE_SIZE), 0, MM_PHYS_PAGE_SIZE);
}

/**
 * @brief Select an upper bound covering free pages in both allocation zones.
 * @return Highest zone hint, or an empty hint when neither zone has one.
 * Caller holds mm_lock; a crossing claim can move the high hint below low RAM.
 */
static struct mm_hint combined_hint(void)
{
    if (!high_hint.section || (low_hint.section && low_hint.pfn > high_hint.pfn))
        return low_hint;
    return high_hint;
}

/** @brief Claim one masked run with explicit reserve authority.
 * @param page_count Nonzero number of 4 KiB pages. @param mask Inclusive byte
 * maximum. @param emergency True only for explicitly admitted recovery.
 * @return Zeroed owned physical base or zero; no callbacks under the PMM lock.
 */
static uint64_t mm_allocate_pages_below(uint32_t page_count, uint64_t mask, bool emergency,
                                        uint32_t alignment)
{
    uint64_t bytes = (uint64_t)page_count * MM_PHYS_PAGE_SIZE;
    if (!page_count || mask < bytes - 1 || mask < MM_PHYS_PAGE_SIZE - 1) return 0;
    uint64_t maximum = (mask - (MM_PHYS_PAGE_SIZE - 1)) / MM_PHYS_PAGE_SIZE;
    uint64_t flags, result;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    struct mm_hint hint = maximum >= MM_DMA32_PFN ? combined_hint() : low_hint;
    result = runtime_ready && free_page_count >= page_count &&
             (emergency || free_page_count - page_count >= emergency_reserve_pages) ?
             scan(hint, 1, maximum, page_count, alignment) : 0;
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
    if (result) clear_pages(result, page_count);
    return result;
}

/** @brief Claim a normal run within a strict inclusive byte mask.
 * @param page_count Nonzero number of pages. @param mask Highest byte.
 * @return Zeroed owned physical base or zero; reserve remains protected.
 */
uint64_t mm_alloc_pages_below(uint32_t page_count, uint64_t mask)
{ return mm_allocate_pages_below(page_count, mask, false, 1); }

/** @brief Claim an order-aligned zeroed run without consuming the emergency reserve. */
uint64_t mm_alloc_aligned_pages_below(uint32_t count, uint64_t mask)
{
    if (!count || (count & (count - 1))) return 0;
    return mm_allocate_pages_below(count, mask, false, count);
}

/** @brief Claim a recovery run within a strict inclusive byte mask.
 * @param page_count Number of pages. @param mask Highest permitted byte.
 * @return Owned zeroed run or zero. No reclaim, callbacks, waits or I/O.
 */
uint64_t mm_alloc_emergency_pages_below(uint32_t page_count, uint64_t mask)
{ return mm_allocate_pages_below(page_count, mask, true, 1); }

/** @brief Claim one run while applying the caller's explicit reserve authority.
 * @param page_count Number of contiguous pages. @param emergency True only for
 * audited recovery callers permitted to use reserve pages.
 * @return Uninitialized owned base, or zero; no reclaim or callbacks under mm_lock.
 */
static uint64_t mm_claim_pages(uint32_t page_count, bool emergency)
{
    if (!page_count) return 0;
    uint64_t flags, result = 0;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    if (runtime_ready && free_page_count >= page_count &&
        (emergency || free_page_count - page_count >= emergency_reserve_pages)) {
        /* One descending pass prefers high memory and also permits a run
         * crossing the DMA32 boundary when no higher interval fits. */
        result = scan(combined_hint(), 1, UINT64_MAX, page_count, 1);
    }
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
    return result;
}

/** @brief Claim and clear a run under the selected reserve policy. */
static uint64_t mm_allocate_pages(uint32_t page_count, bool emergency)
{
    uint64_t physical = mm_claim_pages(page_count, emergency);
    if (physical) clear_pages(physical, page_count);
    return physical;
}

/**
 * @brief Claim and clear a contiguous run, preferring the highest non-DMA32 RAM.
 * @param page_count Nonzero number of 4 KiB pages.
 * @return Zeroed owned physical base or zero; IRQ-safe scan, clearing outside lock.
 */
uint64_t mm_alloc_pages(uint32_t page_count)
{ return mm_allocate_pages(page_count, false); }

/** @brief Allocate one zeroed physical page. @return Owned physical address or zero; caller frees. */
uint64_t mm_alloc_page(void) { return mm_alloc_pages(1); }

static uint64_t claim_charged_pages(uint32_t pages, uintptr_t charge)
{
    uint64_t physical = mm_claim_pages(pages, false);
    if (!physical) {
        if (charge) cgroup2_memory_uncharge(charge, pages);
        return 0;
    }
    if (charge) {
        uint64_t flags, first = physical / MM_PHYS_PAGE_SIZE;
        kernel_spin_lock_irqsave(&mm_lock, &flags);
        struct mm_page_section *section = mm_metadata_find(&memory, first);
        for (uint64_t pfn = first; pfn < first + pages; ++pfn) {
            if (pfn == section->first_pfn + section->pages) section = section->next;
            section->charges[pfn - section->first_pfn] = charge;
        }
        kernel_spin_unlock_irqrestore(&mm_lock, flags);
    }
    return physical;
}

static uint64_t allocate_charged_pages(uint32_t pages, uintptr_t charge)
{
    uint64_t physical = claim_charged_pages(pages, charge);
    if (physical) clear_pages(physical, pages);
    return physical;
}

uint64_t mm_alloc_charged_pages(struct task *task, uint32_t pages, enum memcg_kind kind)
{
    uintptr_t charge = 0;
    if (!pages || (cgroup2_memory_charge && !cgroup2_memory_charge(task, pages, kind, &charge)))
        return 0;
    return allocate_charged_pages(pages, charge);
}

/** @copydoc mm_alloc_file_page_copy */
uint64_t mm_alloc_file_page_copy(const void *data, uint32_t length)
{
    if (!data || !length || length > MM_PHYS_PAGE_SIZE) return 0;
    uintptr_t charge = 0;
    if (cgroup2_memory_charge && !cgroup2_memory_charge(NULL, 1, MEMCG_FILE, &charge))
        return 0;
    uint64_t physical = claim_charged_pages(1, charge);
    if (!physical) return 0;
    uint8_t *page = mm_phys_to_virt(physical);
    __builtin_memcpy(page, data, length);
    if (length < MM_PHYS_PAGE_SIZE)
        __builtin_memset(page + length, 0, MM_PHYS_PAGE_SIZE - length);
    return physical;
}

uint64_t mm_alloc_swapin_page(struct task *task, uintptr_t old, bool force)
{
    uintptr_t charge = 0;
    if (cgroup2_memory_recharge && !cgroup2_memory_recharge(task, old, force, &charge)) return 0;
    return allocate_charged_pages(1, charge);
}

uintptr_t mm_page_charge(uint64_t physical)
{
    uint64_t flags, pfn = physical / MM_PHYS_PAGE_SIZE;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    const struct mm_page_section *section = runtime_ready ? mm_metadata_find(&memory, pfn) : NULL;
    uintptr_t charge = section ? section->charges[pfn - section->first_pfn] : 0;
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
    return charge;
}

/** @brief Allocate one recovery page with explicit emergency reserve authority.
 * @return Owned zeroed page or zero. No reclaim, waits, callbacks or I/O.
 */
uint64_t mm_alloc_emergency_page(void) { return mm_allocate_pages(1, true); }

/** @brief Claim a recovery run from the protected physical pool.
 * @param page_count Number of pages. @return Owned zeroed run or zero.
 * No reclaim, callbacks, waits or I/O.
 */
uint64_t mm_alloc_emergency_pages(uint32_t page_count)
{ return mm_allocate_pages(page_count, true); }

/**
 * @brief Query whether every byte belongs to trusted RAM in the frozen topology.
 * @param phys Inclusive physical byte address.
 * @param bytes Nonzero byte length; the exclusive end must not overflow.
 * @return True for complete trusted RAM, including reserved or currently unmapped RAM.
 * The immutable bootstrap view remains owned permanently; no mapping or reference is acquired.
 */
bool mm_phys_is_ram(uint64_t phys, uint64_t bytes)
{
    if (!runtime_ready || !bytes || bytes > UINT64_MAX - phys) return false;
    const struct mm_topology *topology = trusted_topology;
    uint64_t end = phys + bytes, cursor = phys;
    size_t lo = 0, hi = topology->range_count;
    while (lo < hi) {
        size_t middle = lo + (hi - lo) / 2;
        if (topology->ranges[middle].end <= cursor) lo = middle + 1;
        else hi = middle;
    }
    while (cursor < end && lo < topology->range_count) {
        struct mm_topology_range r = topology->ranges[lo++];
        if (r.start > cursor || !(r.flags & MM_TOPOLOGY_RAM)) return false;
        cursor = r.end < end ? r.end : end;
    }
    return cursor == end;
}

/**
 * @brief Snapshot a managed page's owned reference count without retaining it.
 * @param phys Page-aligned physical address.
 * @return Current references, UINT32_MAX for a saturated page, or zero if absent/free/reserved.
 * IRQ-safe; no ownership transfer.
 */
uint32_t mm_page_refcount(uint64_t phys)
{
    if (!phys || (phys & (MM_PHYS_PAGE_SIZE - 1))) return 0;
    uint64_t flags;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    struct mm_page_section *s = runtime_ready ? mm_metadata_find(&memory, phys / MM_PHYS_PAGE_SIZE) : NULL;
    uint32_t refs = s ? s->refs[phys / MM_PHYS_PAGE_SIZE - s->first_pfn] : 0;
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
    return refs;
}

enum lazy_free_operation { LAZY_FREE_MARK, LAZY_FREE_CHECK, LAZY_FREE_CANCEL };

/** @brief Inspect or change advice while checking the frame's sole ownership.
 * @param phys Aligned physical frame with an independently held reference.
 * @param operation Requested bitmap operation.
 * @return True for a marked exclusive frame on check or a bit transition.
 */
static bool lazy_free_exclusive(uint64_t phys, enum lazy_free_operation operation)
{
    if (!phys || (phys & (MM_PHYS_PAGE_SIZE - 1))) return false;
    uint64_t flags, pfn = phys / MM_PHYS_PAGE_SIZE;
    bool changed = false;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    struct mm_page_section *section = runtime_ready ? mm_metadata_find(&memory, pfn) : NULL;
    if (section) {
        uint64_t offset = pfn - section->first_pfn;
        uint64_t mask = 1ULL << (offset % 64);
        uint64_t *word = &section->lazy_free[offset / 64];
        if (section->refs[offset] == 1) {
            bool marked = (*word & mask) != 0;
            if (operation == LAZY_FREE_MARK && !marked) {
                *word |= mask;
                __atomic_fetch_add(&lazy_free_pages, 1, __ATOMIC_RELAXED);
                changed = true;
            } else if (operation == LAZY_FREE_CANCEL && marked) {
                *word &= ~mask;
                __atomic_fetch_sub(&lazy_free_pages, 1, __ATOMIC_RELAXED);
                changed = true;
            } else if (operation == LAZY_FREE_CHECK) {
                changed = marked;
            }
        }
    }
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
    return changed;
}

bool mm_page_mark_lazy_free(uint64_t phys)
{ return lazy_free_exclusive(phys, LAZY_FREE_MARK); }

bool mm_page_lazy_free_exclusive(uint64_t phys)
{ return lazy_free_exclusive(phys, LAZY_FREE_CHECK); }

bool mm_page_cancel_lazy_free(uint64_t phys)
{ return lazy_free_exclusive(phys, LAZY_FREE_CANCEL); }

bool mm_has_lazy_free_pages(void)
{ return __atomic_load_n(&lazy_free_pages, __ATOMIC_RELAXED) != 0; }

/** @brief Release a reference to a verified usable page under the PMM lock.
 * @param section Metadata section containing pfn. @param pfn Physical page frame.
 * @return True when the page became free.
 */
static bool release_page_locked(struct mm_page_section *section, uint64_t pfn)
{
    uint64_t offset = pfn - section->first_pfn;
    uint32_t *refs = &section->refs[offset];
    if (!*refs || *refs == MM_REF_PINNED || --*refs) return false;
    uint64_t mask = 1ULL << (offset % 64);
    if (section->lazy_free[offset / 64] & mask) {
        section->lazy_free[offset / 64] &= ~mask;
        __atomic_fetch_sub(&lazy_free_pages, 1, __ATOMIC_RELAXED);
    }
    uintptr_t charge = section->charges[offset];
    section->charges[offset] = 0;
    if (charge) cgroup2_memory_uncharge(charge, 1);
    section->free[offset / 64] |= 1ULL << (offset % 64);
    ++section->free_count; ++free_page_count;
    ++proc_freed;
    note_free(section, pfn);
    note_run_free(section, pfn);
    return true;
}

/**
 * @brief Consume one reference per page of an entirely managed run.
 * @param phys Page-aligned physical base; zero, holes and reserved runs are ignored.
 * @param page_count Number of pages; zero or overflowing runs are ignored.
 * IRQ-safe, no reclaim; caller first retires mappings, DMA, and callbacks.
 */
void mm_free_pages(uint64_t phys, uint32_t page_count)
{
    uint64_t bytes = (uint64_t)page_count * MM_PHYS_PAGE_SIZE;
    if (!phys || !page_count || (phys & (MM_PHYS_PAGE_SIZE - 1)) || bytes > UINT64_MAX - phys) return;
    uint64_t flags, first = phys / MM_PHYS_PAGE_SIZE;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    struct mm_page_section *s = runtime_ready ? mm_metadata_find(&memory, first) : NULL;
    struct mm_page_section *start = s;
    for (uint64_t pfn = first; s && pfn < first + page_count; ++pfn) {
        while (s && pfn >= s->first_pfn + s->pages) s = s->next;
        if (!s || pfn < s->first_pfn || !test_bit(s->usable, pfn - s->first_pfn)) { s = NULL; break; }
    }
    if (s) {
        s = start;
        for (uint64_t pfn = first; pfn < first + page_count; ++pfn) {
            while (pfn >= s->first_pfn + s->pages) s = s->next;
            (void)release_page_locked(s, pfn);
        }
    }
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
}

/** @brief Release one physical page reference. @param phys Owned aligned page address. */
void mm_free_page(uint64_t phys) { mm_free_pages(phys, 1); }

/** @brief Release one reference and atomically observe actual reclamation.
 * @param phys Owned aligned physical page. @return True only if it became free.
 * Invalid, free, reserved and saturated pages remain unchanged; IRQ-safe.
 */
bool mm_free_page_reclaimed(uint64_t phys)
{
    if (!phys || (phys & (MM_PHYS_PAGE_SIZE - 1)) ||
        phys > UINT64_MAX - MM_PHYS_PAGE_SIZE) return false;
    uint64_t flags, pfn = phys / MM_PHYS_PAGE_SIZE;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    struct mm_page_section *s = runtime_ready ? mm_metadata_find(&memory, pfn) : NULL;
    bool freed = s && test_bit(s->usable, pfn - s->first_pfn) &&
                 release_page_locked(s, pfn);
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
    return freed;
}

/**
 * @brief Retain one owned page; saturation permanently pins it.
 * @param phys Aligned physical page address; unowned, absent and reserved pages are ignored.
 * IRQ-safe; caller must already own a reference and synchronize object lifetime.
 */
void mm_retain_page(uint64_t phys)
{
    if (!phys || (phys & (MM_PHYS_PAGE_SIZE - 1))) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    struct mm_page_section *s = runtime_ready ? mm_metadata_find(&memory, phys / MM_PHYS_PAGE_SIZE) : NULL;
    if (s) {
        uint32_t *refs = &s->refs[phys / MM_PHYS_PAGE_SIZE - s->first_pfn];
        if (*refs && *refs != MM_REF_PINNED) ++*refs;
    }
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
}

EXPORT_SYMBOL(mm_alloc_pages);
EXPORT_SYMBOL(mm_alloc_pages_below);
EXPORT_SYMBOL(mm_free_pages);
EXPORT_SYMBOL(mm_phys_to_virt);
EXPORT_SYMBOL(mm_virt_to_phys);
EXPORT_SYMBOL(mm_free_memory_kib);

/** @brief Snapshot allocator events under its IRQ-safe lock.
 * @param out Required kernel output; no memory or reference ownership changes.
 */
void mm_proc_snapshot(struct mm_proc_stats *out)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&mm_lock, &flags);
    *out = (struct mm_proc_stats){proc_allocated, proc_freed,
                                  __atomic_load_n(&proc_faults, __ATOMIC_RELAXED)};
    kernel_spin_unlock_irqrestore(&mm_lock, flags);
}
/** @brief Count a user fault without acquiring execution or allocator locks. */
void mm_proc_fault(void)
{
    __atomic_fetch_add(&proc_faults, 1, __ATOMIC_RELAXED);
}
