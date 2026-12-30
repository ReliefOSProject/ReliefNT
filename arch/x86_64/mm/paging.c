#include <linux/spinlock.h>
#include <reliefnt/export.h>
/*
 * ReliefOS x86_64 paging: builds kernel and per-process address spaces.
 * Maps user pages, applies explicit NX/write permissions, and handles protection.
 */
#include <reliefnt/mm.h>
#include <reliefnt/memcg.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/paging.h>
#include <reliefnt/smp.h>
#include <reliefnt/heap.h>
#include <reliefnt/framebuffer.h>
#include <reliefnt/pat.h>
#include <linux/errno.h>
#include <asm/pgtable.h>
#include "internal.h"

/* Some standalone page-table fixtures deliberately omit the cache producer. */
extern void page_cache_note_write(uint64_t) __attribute__((weak));
/* Standalone paging fixtures can also omit the physical advice producer. */
extern bool mm_page_cancel_lazy_free(uint64_t phys) __attribute__((weak));

/** @brief Preserve a confirmed shared file write before a leaf is discarded.
 * @param entry Backed user PTE. Caller stabilizes its page-table ownership.
 */
static void note_dirty_leaf(uint64_t entry)
{
    if ((entry & (RELIEFNT_PAGE_SHARED | RELIEFNT_PAGE_DIRTY | RELIEFNT_PAGE_DEVICE)) ==
        (RELIEFNT_PAGE_SHARED | RELIEFNT_PAGE_DIRTY) && page_cache_note_write)
        page_cache_note_write(entry & RELIEFNT_PHYS_ADDR_MASK);
}

#define PAGE_SIZE 4096ULL
#define PAGE_SIZE_2M 0x200000ULL
#define PAGE_SIZE_FLAG 0x080ULL
#define USER_PDPT_INDEX 0
#define LOW_PD_INDEX 0
#define KERNEL_DIRECT_PML4_INDEX 256u
#define KERNEL_SHARED_PML4_INDEX 511u
#define KERNEL_PD_COUNT 16u /* 16 GiB identity map using 2 MiB leaves. */
#define MMIO_EARLY_PT_TABLE_COUNT 1024u
#define X86_EFER_MSR 0xc0000080u
#define X86_EFER_NXE (1ULL << 11)

static uint64_t kernel_pml4[512] __attribute__((aligned(4096)));
static uint64_t kernel_pdpt[512] __attribute__((aligned(4096)));
static uint64_t kernel_shared_pdpt[512] __attribute__((aligned(4096)));
static uint64_t kernel_pd[KERNEL_PD_COUNT][512] __attribute__((aligned(4096)));
/* User CR3s keep only the supervisor low-identity branch containing the
 * physically linked kernel image; all other low identity leaves are omitted. */
static uint64_t user_kernel_pdpt[512] __attribute__((aligned(4096)));
static uint64_t user_kernel_pd[512] __attribute__((aligned(4096)));
static uint64_t kernel_hole_pml4e;
/* Before mm_init, framebuffer BAR setup can split up to 514 huge PDEs for
 * independent unaligned 512 MiB VRAM and FIFO ranges. 1024 pinned image pages
 * also leave room for the boot scanout aperture; successful mm_init hands
 * subsequent splits to the ordinary physical allocator. */
static uint64_t mmio_early_pt_tables[MMIO_EARLY_PT_TABLE_COUNT][512]
    __attribute__((aligned(4096)));
static uint32_t mmio_early_pt_table_count;
static bool mmio_dynamic_tables_ready;

extern void x86_64_load_cr3(uint64_t cr3);
extern void x86_64_invlpg(uint64_t addr);

/** @brief Retire private MM metadata before a root page can be reused.
 * @param as Root being destroyed. Standalone paging fixtures may omit policy.
 */
extern void mm_context_destroy(struct mm_struct *as) __attribute__((weak));
/** @brief Invalidate a generation-bound device-leaf walk after PTE mutation.
 * @param as Root pinned by the caller; standalone paging fixtures may omit it.
 */
extern void mm_context_device_changed(const struct mm_struct *as) __attribute__((weak));
/** @brief Retain shared-anonymous owners while cloning a root.
 * @param src Source root. @param dst New root. @return Zero or ENOMEM only for
 * an ordinary context/span allocation; no backend callback or I/O is invoked.
 */
extern int mm_shared_clone(struct mm_struct *src, struct mm_struct *dst) __attribute__((weak));
/** @brief Retain a nonresident slot in a newly cloned root.
 * @param src Source root. @param dst Child root. @param page User page.
 * @return Zero or negative errno. ENOMEM means only child context/record
 * allocation failure; slot retention reports its own non-ENOMEM errors.
 * No backend callback or I/O is invoked; fixtures may omit swap support.
 */
extern int mm_swap_clone_leaf(struct mm_struct *src, struct mm_struct *dst,
                              uint64_t page) __attribute__((weak));
/** @brief Drop one nonresident slot owner after its leaf is removed.
 * @param as Live root. @param page Aligned user page.
 */
extern void mm_swap_record_remove(struct mm_struct *as, uint64_t page)
    __attribute__((weak));

/* All first-GiB kernel leaves are split before any user CR3 copies its PDEs.
 * Later BAR attribute changes remain visible through every copied low PDE. */
static uint64_t kernel_low_pt[512][512] __attribute__((aligned(4096)));
#define MMIO_RUN_MAX 256U
#define MMIO_LEASE_MAX 128U
enum mmio_cache_policy {
    MMIO_CACHE_POLICY_UC = 1,
    MMIO_CACHE_POLICY_WB = 2,
    MMIO_CACHE_POLICY_WC = 3,
};
struct mmio_run {
    uint64_t start, end, original_flags;
    uint32_t refs, permanent, policy;
};
struct mmio_lease { uint64_t start, end; uint32_t refs; };
static struct mmio_run mmio_runs[MMIO_RUN_MAX], mmio_work[MMIO_RUN_MAX];
static struct mmio_lease mmio_leases[MMIO_LEASE_MAX], mmio_lease_work[MMIO_LEASE_MAX];
static uint32_t mmio_run_count, mmio_lease_count;
static DEFINE_RAW_SPINLOCK(mmio_lock);
/* Physical-policy owners include high aliases and DEVICE VMA backings. The
 * intrusive nodes outlive every installed alias and are guarded by mmio_lock. */
static struct paging_cache_claim *cache_claims, *cache_claim_tree;
static bool nx_enabled;
static bool mmio_boot_retype_closed;

/** @brief Translate a registry policy to its exact four-KiB PAT selector.
 * @param policy Valid registry cache mode. @return PWT/PCD/PAT leaf bits.
 */
static uint64_t mmio_policy_flags(enum mmio_cache_policy policy)
{
    return policy==MMIO_CACHE_POLICY_UC ? RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD :
           policy==MMIO_CACHE_POLICY_WC ? RELIEFNT_PAGE_PAT : 0;
}
/* Owner-embedded nodes require no allocation and are mutated only under the
 * execution writer, which also excludes fork while this list is inspected. */
static struct paging_writable_alias *writable_aliases;

/** @brief Register an owner's independently retained writable physical page.
 * @param alias Empty node in the long-lived owner. @param physical Aligned page.
 * The execution writer serializes registration, fork, and deregistration.
 */
void paging_writable_alias_add(struct paging_writable_alias *alias,uint64_t physical)
{
    alias->physical=physical;alias->next=writable_aliases;writable_aliases=alias;
}

/** @brief Remove a registered alias before its owner drops the backing.
 * @param alias Previously registered owner-embedded node.
 * The execution writer is held; no references are acquired or dropped.
 */
void paging_writable_alias_remove(struct paging_writable_alias *alias)
{
    struct paging_writable_alias **link=&writable_aliases;
    while(*link && *link!=alias)link=&(*link)->next;
    if(*link)*link=alias->next;
    alias->next=NULL;alias->physical=0;
}

/** @brief Test whether a physical frame has any retained writable alias.
 * @param physical Aligned page identity. @return True if a live owner writes it.
 * The execution writer keeps all inspected owner-embedded nodes alive.
 */
static bool paging_has_writable_alias(uint64_t physical)
{
    for(const struct paging_writable_alias *p=writable_aliases;p;p=p->next)
        if(p->physical==physical)return true;
    return false;
}

/**
 * @brief Copies one physical page without relying on the user virtual mapping.
 * @param destination Allocated physical destination page.
 * @param source Existing physical source page.
 */
static void copy_page(uint64_t destination, uint64_t source)
{
    uint8_t *dst = (uint8_t *)mm_phys_to_virt(destination);
    const uint8_t *src = (const uint8_t *)mm_phys_to_virt(source);
    if (!dst || !src) return;
    __builtin_memcpy(dst, src, PAGE_SIZE);
}

#ifdef RELIEFNT_PHYSICAL_BITS_HOST_TEST
extern uint32_t paging_test_extended_cpuid_eax(uint32_t leaf);
#endif

/** @brief Read EAX from an extended CPU feature leaf without retaining state.
 * @param leaf Extended CPUID function number; subleaf is zero.
 * @return EAX reported by the local CPU. No allocation or ownership transfer.
 */
static uint32_t paging_extended_cpuid_eax(uint32_t leaf)
{
#ifdef RELIEFNT_PHYSICAL_BITS_HOST_TEST
    return paging_test_extended_cpuid_eax(leaf);
#else
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(0));
    return a;
#endif
}

/**
 * @brief Cache the local CPU's immutable physical-address width after probing.
 * @return Width from 32 through 52, or zero when the leaf is absent or invalid.
 * Boot/task/IRQ context without CPU migration; no allocation, locks or mapping
 * changes. Zero is unprobed and one caches an unsupported result. Atomic byte
 * accesses allow a nested cold query to publish the same immutable value.
 * Invalid CPU identities retain the uncached query rather than aliasing CPU0.
 */
uint8_t paging_physical_bits(void)
{
    static uint8_t physical_bits_cache[SMP_MAX_CPUS];
    uint32_t cpu = smp_current_cpu();
    uint8_t cached = cpu < SMP_MAX_CPUS ?
        __atomic_load_n(&physical_bits_cache[cpu], __ATOMIC_RELAXED) : 0;
    if (cached) return cached == 1 ? 0 : cached;

    uint8_t bits = 0;
    if (paging_extended_cpuid_eax(0x80000000u) >= 0x80000008u) {
        uint8_t width = (uint8_t)paging_extended_cpuid_eax(0x80000008u);
        if (width >= 32 && width <= 52) bits = width;
    }
    if (cpu < SMP_MAX_CPUS)
        __atomic_store_n(&physical_bits_cache[cpu], bits ? bits : 1, __ATOMIC_RELAXED);
    return bits;
}

/**
 * Paging enable nx.
 */
static void paging_enable_nx(void)
{
    uint32_t max_extended = 0;
    uint32_t regs[4];
    __asm__ volatile("cpuid"
                     : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]), "=d"(regs[3])
                     : "a"(0x80000000u), "c"(0));
    max_extended = regs[0];
    if (max_extended < 0x80000001u) {
        return;
    }
    __asm__ volatile("cpuid"
                     : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]), "=d"(regs[3])
                     : "a"(0x80000001u), "c"(0));
    if (!(regs[3] & (1u << 20))) {
        return;
    }
    uint32_t lo;
    uint32_t hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(X86_EFER_MSR));
    uint64_t efer = ((uint64_t)hi << 32) | lo;
    efer |= X86_EFER_NXE;
    lo = (uint32_t)efer;
    hi = (uint32_t)(efer >> 32);
    __asm__ volatile("wrmsr" : : "c"(X86_EFER_MSR), "a"(lo), "d"(hi));
    nx_enabled = true;
}

/**
 * Align down.
 * @param value Value supplied by the caller.
 * @param align Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static uint64_t align_down(uint64_t value, uint64_t align)
{
    return value & ~(align - 1);
}

/**
 * Zero table.
 * @param table Value supplied by the caller.
 */
static void zero_table(uint64_t *table)
{
    for (uint32_t i = 0; i < 512; ++i) {
        table[i] = 0;
    }
}

/**
 * @brief Returns the flags used for identity-mapped kernel pages.
 * @param addr Virtual address being mapped; currently reserved for future policy.
 * @return Present, writable, large-page mapping flags.
 */
static uint64_t kernel_page_flags_for(uint64_t addr)
{
    (void)addr;
    return RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE | PAGE_SIZE_FLAG;
}

/** @brief Install temporary low/direct aliases and the separate shared branch.
 * BSP before bootstrap allocation or user roots; enables NX and loads CR3.
 * The later sparse-map publication replaces the temporary direct-map branch.
 */
void paging_init_user_identity(void)
{
    paging_enable_nx();
    zero_table(kernel_pml4);
    zero_table(kernel_pdpt);
    zero_table(kernel_shared_pdpt);

    for (uint64_t table = 0; table < KERNEL_PD_COUNT; ++table) {
        for (uint64_t i = 0; i < 512; ++i) {
            uint64_t addr = (table << 30) + i * PAGE_SIZE_2M;
            uint64_t flags = kernel_page_flags_for(addr);
            kernel_pd[table][i] = flags ? addr | flags : 0;
            if (!table) {
                for (uint32_t page = 0; page < 512; ++page)
                    kernel_low_pt[i][page] = (addr + page * PAGE_SIZE) | (flags & ~PAGE_SIZE_FLAG);
                kernel_pd[table][i] = (uint64_t)(uintptr_t)kernel_low_pt[i] |
                    RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE;
            }
        }
    }

    kernel_pml4[0] = (uint64_t)(uintptr_t)kernel_pdpt | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE;
    /* Temporary high alias reaches the same low pages during bootstrap. The
     * module/device PDPT is separate from both the low and direct branches. */
    kernel_pml4[KERNEL_DIRECT_PML4_INDEX] =
        (uint64_t)(uintptr_t)kernel_pdpt | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE;
    kernel_pml4[KERNEL_SHARED_PML4_INDEX] =
        (uint64_t)(uintptr_t)kernel_shared_pdpt | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE;
    for (uint64_t i = 0; i < KERNEL_PD_COUNT; ++i) {
        kernel_pdpt[i] = (uint64_t)(uintptr_t)kernel_pd[i] | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE;
    }

    /* Kernel text/data remain linked in the low physical window. User roots
     * need that exact supervisor mapping while executing syscalls/interrupts,
     * but inheriting the full low identity map collides with lazy user VMAs.
     * Build a template that preserves only the explicitly reserved kernel
     * hole; every other low-half slot remains available for user mappings. */
    zero_table(user_kernel_pdpt);
    zero_table(user_kernel_pd);
    for (uint32_t pde = (uint32_t)(RELIEFNT_KERNEL_HOLE_START >> 21);
         pde < (uint32_t)(RELIEFNT_KERNEL_HOLE_END >> 21); ++pde) {
        user_kernel_pd[pde] = kernel_pd[0][pde];
    }
    user_kernel_pdpt[0] = (uint64_t)(uintptr_t)user_kernel_pd |
                          RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE;
    kernel_hole_pml4e = (uint64_t)(uintptr_t)user_kernel_pdpt |
                        RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE;

    x86_64_load_cr3((uint64_t)(uintptr_t)kernel_pml4);
}

/** @brief Borrow the image-owned BSP kernel root during map construction.
 * @return Aligned root pointer, never transferred to the caller.
 */
uint64_t *paging_kernel_root_table(void) { return kernel_pml4; }

/** @brief Report whether the BSP enabled the execute-disable mechanism.
 * @return True only when NXE has been enabled successfully.
 */
bool paging_nx_ready(void) { return nx_enabled; }

/** @brief Borrow one boot-time MMIO cache claim for transfer to the new map.
 * @param index Zero-based claim index. @param start Inclusive physical output.
 * @param end Exclusive physical output. @param cache_flags Exact PAT selector.
 * @return True for an existing claim, false for the end or invalid output.
 * BSP only before user address spaces or APs; the registry remains owned here.
 */
bool paging_boot_mmio_run(uint32_t index, uint64_t *start, uint64_t *end,
                          uint64_t *cache_flags)
{
    if (index >= mmio_run_count || !start || !end || !cache_flags) return false;
    *start = mmio_runs[index].start;
    *end = mmio_runs[index].end;
    *cache_flags = mmio_policy_flags(mmio_runs[index].policy);
    return true;
}

/** @brief Activate all direct branches and remove unneeded low identity aliases.
 * @param branches Image-owned 128 PDPT pages populated by the bootstrap builder.
 * BSP only, before APs and user roots. Low VGA/trampoline and the linked kernel
 * hole remain identity mapped; CR3 reload retires the temporary aliases.
 */
void paging_publish_direct_map(uint64_t branches[128][512])
{
    for (uint32_t i = 0; i < 128; ++i)
        kernel_pml4[KERNEL_DIRECT_PML4_INDEX + i] =
            (uintptr_t)branches[i] | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE;
    for (uint32_t i = 0; i < 512; ++i) {
        uint64_t page = (uint64_t)i * PAGE_SIZE;
        if (page >= 0x100000ULL) kernel_low_pt[0][i] = 0;
    }
    for (uint32_t i = 1; i < 512; ++i) {
        uint64_t address = (uint64_t)i * PAGE_SIZE_2M;
        if (address < RELIEFNT_KERNEL_HOLE_START || address >= RELIEFNT_KERNEL_HOLE_END)
            kernel_pd[0][i] = 0;
    }
    for (uint32_t i = 1; i < KERNEL_PD_COUNT; ++i) kernel_pdpt[i] = 0;
    for (uint32_t i = 0; i < mmio_run_count; ++i)
        mmio_runs[i].original_flags |= RELIEFNT_PAGE_NOEXEC;
    x86_64_load_cr3((uint64_t)(uintptr_t)kernel_pml4);
}

void paging_init_cpu(void)
{
    paging_enable_nx();
}

/**
 * Paging kernel cr3.
 * @return The value or status produced by the operation.
 */
uint64_t paging_kernel_cr3(void)
{
    return (uint64_t)(uintptr_t)kernel_pml4;
}

/* CPU-local CR3 observations and the globally published change sequence. */
static uint64_t mm_change_seq;
static struct paging_cpu_cr3 {
    uint64_t root;
    uint64_t sequence;
} __attribute__((aligned(64))) cr3_state[SMP_MAX_CPUS];

/** @brief Load CR3 after snapshotting the globally published mapping sequence.
 * @param cr3 Physical root, or zero to select the kernel root.
 * @return None. Caller owns the local CPU with interrupts disabled. An update
 * during the load remains newer than the saved snapshot and causes another reload.
 */
void paging_load_cr3(uint64_t cr3)
{
    uint64_t value = cr3 ? cr3 : paging_kernel_cr3();
    struct paging_cpu_cr3 *state = &cr3_state[smp_current_cpu()];
    bool switching = __atomic_load_n(&state->root, __ATOMIC_RELAXED) != value;
    /* A concurrent update after this snapshot must trigger the next reload. */
    uint64_t sequence = __atomic_load_n(&mm_change_seq, __ATOMIC_ACQUIRE);
    /* Zero is conservative before the first tracked load and across a switch.
     * Order that publication before MOV CR3, and publish the concrete root
     * only after MOV CR3 has discarded the old nonglobal translations. */
    if (switching) __atomic_store_n(&state->root, 0, __ATOMIC_SEQ_CST);
    x86_64_load_cr3(value);
    state->sequence = sequence;
    if (switching) __atomic_store_n(&state->root, value, __ATOMIC_RELEASE);
}

/** @brief Test if a CPU could retain translations for a given user root.
 * @param cpu Logical CPU index below SMP_MAX_CPUS.
 * @param root Nonzero physical user root.
 * @return True for the root itself, an in-flight switch or untracked state.
 * The shootdown caller must order its page-table stores before sampling.
 */
bool paging_cpu_may_use_cr3(uint32_t cpu, uint64_t root)
{
    uint64_t loaded = __atomic_load_n(&cr3_state[cpu].root, __ATOMIC_ACQUIRE);
    return !loaded || loaded == root;
}

/**
 * @brief Publish a mapping change so the next user return reloads CR3.
 * @return None. Safe for concurrent mapping owners; release ordering publishes
 * preceding page-table changes to acquiring sequence readers.
 */
void paging_note_mm_change(void)
{
    __atomic_fetch_add(&mm_change_seq, 1, __ATOMIC_RELEASE);
}

/**
 * @brief Read the globally published mapping-change sequence.
 * @return Acquired sequence value; wraps modulo 2^64 and does not own a page.
 */
uint64_t paging_mm_change_seq(void)
{
    return __atomic_load_n(&mm_change_seq, __ATOMIC_ACQUIRE);
}

/**
 * @brief Reload CR3 on return-to-user only when the address space changed.
 *
 * The per-page invlpg at each mapping site already drops the specific stale
 * translation; a return to the same task that mapped nothing keeps its live
 * TLB.  The sequence check reloads conservatively after any mapping change,
 * preserving the full non-global flush the lazy loader and munmap rely on.
 * @param cr3 Physical root, or zero for the kernel root.
 * @return None. Caller owns this CPU's CR3 observations; the sequence is global.
 */
void paging_load_cr3_if_changed(uint64_t cr3)
{
    uint64_t value = cr3 ? cr3 : paging_kernel_cr3();
    const struct paging_cpu_cr3 *state = &cr3_state[smp_current_cpu()];
    if (value == __atomic_load_n(&state->root, __ATOMIC_RELAXED) &&
        paging_mm_change_seq() == state->sequence)
        return;
    paging_load_cr3(value);
}

/** @brief Check CPU physical-address representation without inferring mapping.
 * @param phys First physical byte. @param len Byte length, including zero.
 * @return True if the range fits the CPU physical width without overflow.
 */
bool paging_phys_addressable(uint64_t phys, uint64_t len)
{
    uint8_t bits = paging_physical_bits();
    if (!bits) return false;
    uint64_t limit = 1ULL << bits;
    return phys < limit && len <= limit - phys;
}

/**
 * @brief Inspect one direct-map leaf and report the remainder of its table span.
 * @param phys Physical byte below the direct-map and CPU limits.
 * @param span Required output bytes before a page-table boundary.
 * @return True only for a present supervisor mapping to the same physical byte.
 * Kernel tables are trusted-owned; the private table accessor cannot recurse
 * into public coverage validation.
 */
static bool direct_leaf(uint64_t phys, uint64_t *span)
{
    uint64_t address = RELIEFNT_KERNEL_DIRECT_MAP_BASE + phys;
    uint64_t entry = kernel_pml4[(address >> 39) & 511u];
    *span = (1ULL << 39) - (phys & ((1ULL << 39) - 1));
    if (!(entry & RELIEFNT_PAGE_PRESENT) || (entry & (RELIEFNT_PAGE_USER | PAGE_SIZE_FLAG)))
        return false;
    uint64_t *table = paging_trusted_table_alias(entry & RELIEFNT_PHYS_ADDR_MASK);
    if (!table) return false;
    entry = table[(address >> 30) & 511u];
    *span = (1ULL << 30) - (phys & ((1ULL << 30) - 1));
    if (!(entry & RELIEFNT_PAGE_PRESENT) || (entry & RELIEFNT_PAGE_USER)) return false;
    if (entry & PAGE_SIZE_FLAG)
        return (entry & RELIEFNT_PHYS_ADDR_MASK & ~((1ULL << 30) - 1)) ==
               (phys & ~((1ULL << 30) - 1));
    table = paging_trusted_table_alias(entry & RELIEFNT_PHYS_ADDR_MASK);
    if (!table) return false;
    entry = table[(address >> 21) & 511u];
    *span = PAGE_SIZE_2M - (phys & (PAGE_SIZE_2M - 1));
    if (!(entry & RELIEFNT_PAGE_PRESENT) || (entry & RELIEFNT_PAGE_USER)) return false;
    if (entry & PAGE_SIZE_FLAG)
        return (entry & RELIEFNT_PHYS_ADDR_MASK & ~(PAGE_SIZE_2M - 1)) ==
               (phys & ~(PAGE_SIZE_2M - 1));
    table = paging_trusted_table_alias(entry & RELIEFNT_PHYS_ADDR_MASK);
    if (!table) return false;
    entry = table[(address >> 12) & 511u];
    *span = PAGE_SIZE - (phys & (PAGE_SIZE - 1));
    return (entry & RELIEFNT_PAGE_PRESENT) && !(entry & RELIEFNT_PAGE_USER) &&
           (entry & RELIEFNT_PHYS_ADDR_MASK) == (phys & ~(PAGE_SIZE - 1));
}

/** @brief Check actual supervisor direct-map coverage and physical identity.
 * @param phys First physical byte. @param len Byte length, including zero.
 * @return True only when the complete range is representable and identity mapped.
 */
bool paging_kernel_direct_map_range(uint64_t phys, uint64_t len)
{
    if (phys >= RELIEFNT_KERNEL_DIRECT_MAP_SIZE ||
        len > RELIEFNT_KERNEL_DIRECT_MAP_SIZE - phys ||
        !paging_phys_addressable(phys, len)) return false;
    while (len) {
        uint64_t span;
        if (!direct_leaf(phys, &span)) return false;
        if (span > len) span = len;
        phys += span; len -= span;
    }
    return true;
}

/** @brief Obtain the normalized policy of a direct leaf while holding mmio_lock.
 * @param phys Aligned physical page. @param flags Receives 4 KiB PWT/PCD/PAT bits.
 * @return True when a matching direct leaf exists; no allocation or I/O.
 * Large-page PAT is translated from bit 12; the large-page PS bit is not PAT.
 */
static bool direct_cache_flags_locked(uint64_t phys,uint64_t *flags)
{
    if(!flags || (phys&(PAGE_SIZE-1)) || !paging_kernel_direct_map_range(phys,PAGE_SIZE))return false;
    uint64_t address=RELIEFNT_KERNEL_DIRECT_MAP_BASE+phys;
    uint64_t entry=kernel_pml4[(address>>39)&511u];
    uint64_t *table=paging_trusted_table_alias(entry&RELIEFNT_PHYS_ADDR_MASK);
    if(!table)return false;
    entry=table[(address>>30)&511u];
    bool large=(entry&PAGE_SIZE_FLAG)!=0;
    if(!large) {
        table=paging_trusted_table_alias(entry&RELIEFNT_PHYS_ADDR_MASK);
        if(!table)return false;
        entry=table[(address>>21)&511u];large=(entry&PAGE_SIZE_FLAG)!=0;
        if(!large) {
            table=paging_trusted_table_alias(entry&RELIEFNT_PHYS_ADDR_MASK);
            if(!table)return false;
            entry=table[(address>>12)&511u];
        }
    }
    *flags=entry&(RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD);
    if(entry&(large ? (1ULL<<12) : RELIEFNT_PAGE_PAT))*flags|=RELIEFNT_PAGE_PAT;
    return true;
}

/** @brief Obtain the normalized cache policy of a direct-mapped physical page.
 * @param phys Aligned physical page. @param flags Receives 4 KiB PWT/PCD/PAT bits.
 * @return True when a matching direct leaf exists; no allocation or I/O.
 */
bool paging_kernel_direct_cache_flags(uint64_t phys,uint64_t *flags)
{
    raw_spin_lock(&mmio_lock);
    bool found=direct_cache_flags_locked(phys,flags);
    raw_spin_unlock(&mmio_lock);
    return found;
}

/* Intrusive AVL interval index: bounds include every claim in each subtree.
 * Storage belongs to the claim owner; all operations hold mmio_lock. */
enum cache_query_kind { CACHE_QUERY_EXISTS, CACHE_QUERY_COMPATIBLE,
    CACHE_QUERY_SELECT, CACHE_QUERY_ORIGINAL, CACHE_QUERY_DEFER };
struct cache_query {
    uint64_t start, end, policy, original;
    enum cache_query_kind kind;
    bool found, known, pending, failed;
};
#ifdef RELIEFNT_MM_TEST_STATS
static uint64_t paging_cache_node_visits;
#define CACHE_NODE_VISIT() (++paging_cache_node_visits)
#else
#define CACHE_NODE_VISIT() ((void)0)
#endif

/** @brief Read an interval-index subtree height.
 * @param node Borrowed node, nullable. @return Height or zero for an empty subtree.
 */
static int cache_tree_height(const struct paging_cache_claim *node)
{ return node ? node->tree_height : 0; }
/** @brief Refresh the height and maximum endpoint of an indexed claim.
 * @param node Nonnull node whose child metadata is already current.
 */
static void cache_tree_update(struct paging_cache_claim *node)
{
    int left=cache_tree_height(node->left),right=cache_tree_height(node->right);
    node->tree_height=1+(left>right ? left : right);node->subtree_end=node->end;
    if(node->left && node->left->subtree_end>node->subtree_end)node->subtree_end=node->left->subtree_end;
    if(node->right && node->right->subtree_end>node->subtree_end)node->subtree_end=node->right->subtree_end;
}
/** @brief Compare unique physical-start and owner-address index keys.
 * @param a First live owner. @param b Second live owner.
 * @return Negative, zero or positive in total index order.
 */
static int cache_tree_compare(const struct paging_cache_claim *a,const struct paging_cache_claim *b)
{
    if(a->start!=b->start)return a->start<b->start ? -1 : 1;
    return (uintptr_t)a<(uintptr_t)b ? -1 : (uintptr_t)a>(uintptr_t)b;
}
/** @brief Rotate a right-heavy interval subtree while retaining its owners.
 * @param root Root with a right child. @return New balanced subtree root.
 */
static struct paging_cache_claim *cache_tree_rotate_left(struct paging_cache_claim *root)
{
    struct paging_cache_claim *next=root->right;root->right=next->left;next->left=root;
    cache_tree_update(root);cache_tree_update(next);return next;
}
/** @brief Rotate a left-heavy interval subtree while retaining its owners.
 * @param root Root with a left child. @return New balanced subtree root.
 */
static struct paging_cache_claim *cache_tree_rotate_right(struct paging_cache_claim *root)
{
    struct paging_cache_claim *next=root->left;root->left=next->right;next->right=root;
    cache_tree_update(root);cache_tree_update(next);return next;
}
/** @brief Restore AVL height and endpoint invariants after a subtree mutation.
 * @param root Nonnull mutated root. @return Balanced subtree root.
 */
static struct paging_cache_claim *cache_tree_balance(struct paging_cache_claim *root)
{
    cache_tree_update(root);
    int delta=cache_tree_height(root->left)-cache_tree_height(root->right);
    if(delta>1) {
        if(cache_tree_height(root->left->left)<cache_tree_height(root->left->right))
            root->left=cache_tree_rotate_left(root->left);
        return cache_tree_rotate_right(root);
    }
    if(delta< -1) {
        if(cache_tree_height(root->right->right)<cache_tree_height(root->right->left))
            root->right=cache_tree_rotate_right(root->right);
        return cache_tree_rotate_left(root);
    }
    return root;
}
/** @brief Insert one inactive-in-index owner into an AVL interval subtree.
 * @param root Current subtree, nullable. @param node Distinct owned claim.
 * @return New subtree root. No allocation or callbacks occur.
 */
static struct paging_cache_claim *cache_tree_insert(struct paging_cache_claim *root,
                                                     struct paging_cache_claim *node)
{
    if(!root) {node->left=node->right=NULL;node->tree_height=1;node->subtree_end=node->end;return node;}
    CACHE_NODE_VISIT();
    if(cache_tree_compare(node,root)<0)root->left=cache_tree_insert(root->left,node);
    else root->right=cache_tree_insert(root->right,node);
    return cache_tree_balance(root);
}
/** @brief Remove an exact owner without moving another owner's storage.
 * @param root Current subtree, nullable. @param node Indexed claim to remove.
 * @return New subtree root. No allocation or callbacks occur.
 */
static struct paging_cache_claim *cache_tree_remove(struct paging_cache_claim *root,
                                                     struct paging_cache_claim *node)
{
    if(!root)return NULL;
    CACHE_NODE_VISIT();
    int order=cache_tree_compare(node,root);
    if(order<0)root->left=cache_tree_remove(root->left,node);
    else if(order>0)root->right=cache_tree_remove(root->right,node);
    else if(!root->left)return root->right;
    else if(!root->right)return root->left;
    else if(cache_tree_height(root->left)>cache_tree_height(root->right)) {
        root=cache_tree_rotate_right(root);root->right=cache_tree_remove(root->right,node);
    } else {
        root=cache_tree_rotate_left(root);root->left=cache_tree_remove(root->left,node);
    }
    return cache_tree_balance(root);
}
/** @brief Visit only physical-policy intervals that can intersect a query.
 * @param node Current indexed subtree, nullable. @param query In/out query state.
 * The MMIO lock is held; no allocation, provider callback or I/O occurs.
 */
static void cache_tree_query(struct paging_cache_claim *node,struct cache_query *query)
{
    if(!node || query->failed ||
       (query->found && (query->kind==CACHE_QUERY_EXISTS || query->kind==CACHE_QUERY_ORIGINAL)))return;
    CACHE_NODE_VISIT();
    if(node->subtree_end<=query->start)return;
    cache_tree_query(node->left,query);
    if(query->failed || (query->found && (query->kind==CACHE_QUERY_EXISTS ||
       query->kind==CACHE_QUERY_ORIGINAL)) || node->start>=query->end)return;
    if(node->end>query->start) {
        if(query->kind==CACHE_QUERY_EXISTS)query->found=true;
        else if(query->kind==CACHE_QUERY_COMPATIBLE) {
            if(node->flags!=query->policy)query->failed=true;
        } else if(query->kind==CACHE_QUERY_SELECT) {
            if((query->known && query->policy!=node->flags) ||
               (node->restore_pending && query->pending && query->original!=node->restore_flags))
                query->failed=true;
            else {
                query->known=true;query->policy=node->flags;
                if(node->restore_pending){query->pending=true;query->original=node->restore_flags;}
            }
        } else if(query->kind==CACHE_QUERY_ORIGINAL) {
            if(node->restore_pending){query->found=true;query->original=node->restore_flags;}
        } else {
            node->restore_flags=query->original;node->restore_pending=true;query->found=true;
        }
    }
    cache_tree_query(node->right,query);
}

/** @brief Test active physical-policy owners for overlap under mmio_lock.
 * @param start Inclusive aligned physical page. @param end Exclusive end.
 * @return True if any independently owned policy intersects the range.
 */
static bool cache_claim_overlaps(uint64_t start,uint64_t end)
{
    struct cache_query query={.start=start,.end=end,.kind=CACHE_QUERY_EXISTS};
    cache_tree_query(cache_claim_tree,&query);return query.found;
}

/** @brief Check overlapping physical-policy owners under mmio_lock.
 * @param start Inclusive aligned physical page. @param end Exclusive end.
 * @param flags Exact normalized PWT/PCD/PAT policy. @return True when compatible.
 */
static bool cache_claim_compatible(uint64_t start,uint64_t end,uint64_t flags)
{
    struct cache_query query={.start=start,.end=end,.policy=flags,.kind=CACHE_QUERY_COMPATIBLE};
    cache_tree_query(cache_claim_tree,&query);return !query.failed;
}

/** @brief Select and register a DEVICE page's physical cache policy.
 * @param claim Empty owner-embedded node. @param physical Aligned physical page.
 * @param flags Receives its normalized policy. @return True on success.
 * Existing direct or high aliases establish the policy; otherwise it is zero.
 * No allocation, provider callback or I/O occurs under the shared MMIO lock.
 */
bool paging_cache_claim_select(struct paging_cache_claim *claim,uint64_t physical,
                               uint64_t *flags)
{
    if(!claim || claim->active || !flags || !physical || (physical&(PAGE_SIZE-1)) ||
       !paging_phys_addressable(physical,PAGE_SIZE))return false;
    uint64_t end=physical+PAGE_SIZE,policy=0;
    raw_spin_lock(&mmio_lock);
    bool direct=direct_cache_flags_locked(physical,&policy);
    struct cache_query query={.start=physical,.end=end,.policy=policy,
                              .known=direct,.kind=CACHE_QUERY_SELECT};
    cache_tree_query(cache_claim_tree,&query);
    if(query.failed){raw_spin_unlock(&mmio_lock);return false;}
    *claim=(struct paging_cache_claim){.next=cache_claims,.previous=&cache_claims,.start=physical,
        .end=end,.flags=query.policy,.restore_flags=query.original,.active=true,
        .direct=direct,.restore_pending=query.pending};
    if(cache_claims)cache_claims->previous=&claim->next;
    cache_claims=claim;cache_claim_tree=cache_tree_insert(cache_claim_tree,claim);*flags=query.policy;
    raw_spin_unlock(&mmio_lock);
    return true;
}

/* A PCI BAR can include a small firmware scanout in the sparse direct
 * map. Permit that overlap only for permanent non-RAM MMIO leaves with
 * exactly the same PAT type. Transient aliases must never be captured. */
static bool permanent_io_alias(uint64_t page, uint64_t flags)
{
    uint64_t existing;
    if (mm_phys_is_ram(page, PAGE_SIZE) || !direct_cache_flags_locked(page, &existing) ||
        existing != flags) return false;
    for (uint32_t i = 0; i < mmio_run_count; ++i) {
        const struct mmio_run *run = &mmio_runs[i];
        if (run->start > page) break;
        if (run->end > page)
            return run->permanent && run->policy != MMIO_CACHE_POLICY_WB &&
                   mmio_policy_flags(run->policy) == flags;
    }
    return false;
}

static bool claim_io_range(struct paging_cache_claim *claim, uint64_t physical,
                           uint64_t bytes, uint64_t flags, bool bar)
{
    const uint64_t mask=RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD|RELIEFNT_PAGE_PAT;
    if(!claim || claim->active || !physical || (physical&(PAGE_SIZE-1)) || !bytes ||
       (bytes&(PAGE_SIZE-1)) || (flags&~mask) || !paging_phys_addressable(physical,bytes))
        return false;
    uint64_t first,last,end=physical+bytes;
    raw_spin_lock(&mmio_lock);
    uint64_t cursor = physical;
    while (paging_kernel_direct_map_next(cursor, end, &first, &last)) {
        for (uint64_t page = first; page < last; page += PAGE_SIZE) {
            if (!bar || !permanent_io_alias(page, flags)) {
                raw_spin_unlock(&mmio_lock);
                return false;
            }
        }
        cursor = last;
    }
    if (!cache_claim_compatible(physical,end,flags)) {
        raw_spin_unlock(&mmio_lock);return false;
    }
    *claim=(struct paging_cache_claim){.next=cache_claims,.previous=&cache_claims,.start=physical,
        .end=end,.flags=flags,.active=true};
    if(cache_claims)cache_claims->previous=&claim->next;
    cache_claims=claim;cache_claim_tree=cache_tree_insert(cache_claim_tree,claim);
    raw_spin_unlock(&mmio_lock);
    return true;
}

bool paging_cache_claim_exact(struct paging_cache_claim *claim, uint64_t physical,
                              uint64_t bytes, uint64_t flags)
{
    return claim_io_range(claim, physical, bytes, flags, false);
}

bool paging_cache_claim_bar(struct paging_cache_claim *claim, uint64_t physical,
                            uint64_t bytes, uint64_t flags)
{
    return claim_io_range(claim, physical, bytes, flags, true);
}

/** @brief Merge two adjacent equal-policy physical owners atomically.
 * @param first Earlier owned claim. @param second Later owned claim, consumed
 * on success. @return True if merged, otherwise both remain unchanged.
 */
bool paging_cache_claim_merge(struct paging_cache_claim *first,
                              struct paging_cache_claim *second)
{
    if(!first || !second || first==second)return false;
    raw_spin_lock(&mmio_lock);
    if(!first->active || !second->active || !first->previous || !second->previous ||
       *first->previous!=first || *second->previous!=second ||
       first->direct || second->direct || first->end!=second->start ||
       first->flags!=second->flags) {
        raw_spin_unlock(&mmio_lock);return false;
    }
    cache_claim_tree=cache_tree_remove(cache_claim_tree,first);
    cache_claim_tree=cache_tree_remove(cache_claim_tree,second);
    first->end=second->end;*second->previous=second->next;
    if(second->next)second->next->previous=second->previous;
    *second=(struct paging_cache_claim){0};
    cache_claim_tree=cache_tree_insert(cache_claim_tree,first);
    raw_spin_unlock(&mmio_lock);
    return true;
}

/**
 * @brief Find the first contiguous identity-mapped physical run in an interval.
 * @param start Inclusive page-aligned physical search start.
 * @param end Exclusive page-aligned physical search end.
 * @param mapped_start Required output for the first mapped page.
 * @param mapped_end Required output for its exclusive contiguous mapped end.
 * @return True for a nonempty mapped run, false for invalid or uncovered input.
 */
bool paging_kernel_direct_map_next(uint64_t start, uint64_t end,
                                   uint64_t *mapped_start, uint64_t *mapped_end)
{
    if (!mapped_start || !mapped_end || start >= end || (start | end) & (PAGE_SIZE - 1) ||
        start >= RELIEFNT_KERNEL_DIRECT_MAP_SIZE) return false;
    if (end > RELIEFNT_KERNEL_DIRECT_MAP_SIZE) end = RELIEFNT_KERNEL_DIRECT_MAP_SIZE;
    uint8_t bits = paging_physical_bits();
    if (!bits) return false;
    uint64_t limit = 1ULL << bits;
    if (end > limit) end = limit;
    bool found = false;
    while (start < end) {
        uint64_t span;
        bool mapped = direct_leaf(start, &span);
        if (span > end - start) span = end - start;
        if (mapped && !found) { *mapped_start = start; found = true; }
        if (!mapped && found) break;
        start += span;
    }
    if (found) *mapped_end = start;
    return found;
}

/** @brief Translate an admitted physical byte into the shared supervisor window.
 * @param phys Physical address, not an arbitrary CPU or MMIO pointer.
 * @return Borrowed mapping or NULL outside the window; no allocation/reference
 * or page ownership transfer. Caller owns physical backing for all accesses.
 */
void *paging_kernel_direct_map(uint64_t phys)
{
    if (!paging_kernel_direct_map_range(phys, 1)) {
        return NULL;
    }
    return (void *)(uintptr_t)(RELIEFNT_KERNEL_DIRECT_MAP_BASE + phys);
}

/** @brief Make future MMIO splits use allocator-owned table pages.
 * @return None. Boot calls this only after mm_init has initialized its bitmap.
 * Existing early tables remain pinned in the kernel image for every CR3.
 */
void paging_mmio_allocator_ready(void)
{
    mmio_dynamic_tables_ready = true;
}

/** @brief Allocate a split table from pinned early BSS or the physical allocator.
 * @param physical Required output for the table page's physical address.
 * @return Kernel direct-map pointer, or NULL if the selected source is exhausted.
 * The early reserve is never returned to the allocator; its storage is part of
 * the image range reserved by mm_init. Dynamic allocation begins only after
 * the one-way readiness handoff.
 */
static uint64_t *mmio_allocate_split_table(uint64_t *physical)
{
    uint64_t page;
    uint64_t *table;
    if (mmio_dynamic_tables_ready) {
        page = mm_alloc_page();
        if (!page) return NULL;
        table = (uint64_t *)mm_phys_to_virt(page);
        if (!table) {
            mm_free_page(page);
            return NULL;
        }
    } else {
        if (mmio_early_pt_table_count >= MMIO_EARLY_PT_TABLE_COUNT) return NULL;
        page = (uint64_t)(uintptr_t)mmio_early_pt_tables[mmio_early_pt_table_count];
        table = (uint64_t *)mm_phys_to_virt(page);
        if (!table) return NULL;
        ++mmio_early_pt_table_count;
    }
    *physical = page;
    return table;
}

/** @brief Find the direct-map PDE through the currently installed kernel root.
 * @param phys Physical byte in the direct-map window.
 * @return Borrowed PDE or NULL for an absent or unsupported upper leaf.
 * Caller serializes mutation; trusted table aliases never invoke coverage.
 */
static uint64_t *direct_pde(uint64_t phys)
{
    uint64_t address = RELIEFNT_KERNEL_DIRECT_MAP_BASE + phys;
    uint64_t entry = kernel_pml4[(address >> 39) & 511u];
    if (!(entry & RELIEFNT_PAGE_PRESENT) || (entry & PAGE_SIZE_FLAG)) return NULL;
    uint64_t *pdpt = paging_trusted_table_alias(entry & RELIEFNT_PHYS_ADDR_MASK);
    if (!pdpt) return NULL;
    entry = pdpt[(address >> 30) & 511u];
    if (!(entry & RELIEFNT_PAGE_PRESENT) || (entry & PAGE_SIZE_FLAG)) return NULL;
    uint64_t *pd = paging_trusted_table_alias(entry & RELIEFNT_PHYS_ADDR_MASK);
    return pd ? &pd[(address >> 21) & 511u] : NULL;
}

/** @brief Obtain a shared 4 KiB kernel leaf, splitting only its original PDE.
 * @param phys Physical address in the kernel map.
 * @return Borrowed PTE pointer, or NULL on allocation failure. mmio_lock held.
 * Newly split page tables belong to the kernel map until shutdown, not a BAR.
 */
static uint64_t *mmio_leaf(uint64_t phys)
{
    uint64_t *pde = direct_pde(phys);
    if (!pde || !(*pde & RELIEFNT_PAGE_PRESENT)) return NULL;
    if (*pde & PAGE_SIZE_FLAG) {
        uint64_t page;
        uint64_t *pt = mmio_allocate_split_table(&page);
        if (!pt) return NULL;
        uint64_t base = *pde & RELIEFNT_PHYS_ADDR_MASK & ~(PAGE_SIZE_2M - 1);
        uint64_t flags = *pde & ~RELIEFNT_PHYS_ADDR_MASK & ~PAGE_SIZE_FLAG;
        /* Large-page PAT is bit 12; in a 4 KiB PTE it is bit 7. */
        if (*pde & (1ULL << 12)) flags |= RELIEFNT_PAGE_PAT;
        for (uint32_t i = 0; i < 512; ++i) pt[i] = (base + i * PAGE_SIZE) | flags;
        __atomic_store_n(pde, page | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE, __ATOMIC_RELEASE);
    }
    if (!(*pde & RELIEFNT_PAGE_PRESENT)) return NULL;
    uint64_t *pt = paging_trusted_table_alias(*pde & RELIEFNT_PHYS_ADDR_MASK);
    return pt ? &pt[(phys >> 12) & 511] : NULL;
}
/** @brief Return a leaf only when its PDE has already been split.
 * @param phys Physical address in the kernel direct map.
 * @return Borrowed leaf PTE or NULL. mmio_lock held; does not allocate.
 */
static uint64_t *mmio_existing_leaf(uint64_t phys)
{
    uint64_t *pde = direct_pde(phys);
    if (!pde || !(*pde & RELIEFNT_PAGE_PRESENT) || (*pde & PAGE_SIZE_FLAG)) return NULL;
    uint64_t *pt = paging_trusted_table_alias(*pde & RELIEFNT_PHYS_ADDR_MASK);
    return pt ? &pt[(phys >> 12) & 511] : NULL;
}

/** @brief Keep retained VGA/trampoline identity attributes coherent with aliases.
 * @param phys Physical page whose direct-map leaf changed.
 * @param entry New complete direct-map PTE for that physical page.
 * Only the first MiB retains a low identity alias outside the kernel image.
 */
static void mmio_update_low_alias(uint64_t phys, uint64_t entry)
{
    if (phys < 0x100000ULL) kernel_low_pt[0][phys >> 12] = entry;
}

/** @brief Append a sorted run, coalescing only identical adjacent states.
 * @param run Sorted candidate record.
 * @return True if the bounded workspace had room.
 */
static bool mmio_run_append(const struct mmio_run *run, uint32_t *count)
{
    if (*count && mmio_work[*count - 1].end == run->start) {
        struct mmio_run *previous = &mmio_work[*count - 1];
        if (previous->original_flags == run->original_flags &&
            previous->refs == run->refs && previous->permanent == run->permanent &&
            previous->policy == run->policy) {
            previous->end = run->end;
            return true;
        }
    }
    if (*count >= MMIO_RUN_MAX) return false;
    mmio_work[(*count)++] = *run;
    return true;
}

/** @brief Find deferred original PTE flags for a retained direct-map page.
 * @param page Aligned physical page. @param flags Receives original flags.
 * @return True when a claim carries the saved flags. The MMIO lock is held;
 * overlapping claims receive the same original flags before publication.
 */
static bool cache_claim_deferred_original(uint64_t page,uint64_t *flags)
{
    struct cache_query query={.start=page,.end=page+PAGE_SIZE,.kind=CACHE_QUERY_ORIGINAL};
    cache_tree_query(cache_claim_tree,&query);
    if(query.found)*flags=query.original;
    return query.found;
}

/** @brief Add an unowned page-table gap as runs of equal original PTE flags.
 * @param start Aligned inclusive physical address.
 * @param end Aligned exclusive physical address.
 * @param permanent Bootstrap claim state.
 * @param count Candidate run count, updated on success.
 * @return True if every run fit. Page-table leaves were preflighted already.
 */
static bool mmio_append_new_range(uint64_t start, uint64_t end, bool permanent,
                                  enum mmio_cache_policy policy, uint32_t *count)
{
    uint64_t run_start = start, original_flags = 0;
    bool have_run = false;
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        uint64_t *pte = mmio_existing_leaf(p);
        if (!pte) return false;
        uint64_t flags = *pte & ~RELIEFNT_PHYS_ADDR_MASK;
        if (policy == MMIO_CACHE_POLICY_WB) {
            if (!(flags & RELIEFNT_PAGE_PRESENT) ||
                !(flags & RELIEFNT_PAGE_WRITABLE) ||
                (flags & RELIEFNT_PAGE_USER) ||
                (*pte & RELIEFNT_PHYS_ADDR_MASK) != p ||
                (flags & (RELIEFNT_PAGE_PWT | RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_PAT)))
                return false;
        }
        /* A newly acquired lease can follow a closed lease while a DEVICE
         * claim still owns its UC alias. Preserve the first lease's original
         * flags rather than adopting the temporarily retained UC PTE. */
        (void)cache_claim_deferred_original(p,&flags);
        if (have_run && flags != original_flags) {
            struct mmio_run run = {run_start, p, original_flags,
                                   permanent ? 0u : 1u, permanent ? 1u : 0u,
                                   (uint32_t)policy};
            if (!mmio_run_append(&run, count)) return false;
            run_start = p;
            original_flags = flags;
        } else if (!have_run) {
            run_start = p;
            original_flags = flags;
            have_run = true;
        }
    }
    if (have_run) {
        struct mmio_run run = {run_start, end, original_flags,
                               permanent ? 0u : 1u, permanent ? 1u : 0u,
                               (uint32_t)policy};
        if (!mmio_run_append(&run, count)) return false;
    }
    return true;
}

/** @brief Build an acquisition result without changing the live registry.
 * @param start Inclusive aligned range start.
 * @param end Exclusive aligned range end.
 * @param permanent Whether this is an idempotent permanent bootstrap claim.
 * @param count Output candidate run count.
 * @return False on reference or interval-capacity exhaustion.
 */
static bool mmio_plan_acquire(uint64_t start, uint64_t end, bool permanent,
                              enum mmio_cache_policy policy,
                              uint32_t *count)
{
    uint32_t out = 0;
    uint64_t cursor = start;
    for (uint32_t i = 0; i < mmio_run_count; ++i) {
        const struct mmio_run *old = &mmio_runs[i];
        if (old->end <= start || old->start >= end) {
            if (old->start >= end && cursor < end) {
                if (!mmio_append_new_range(cursor, end, permanent, policy, &out)) return false;
                cursor = end;
            }
            if (!mmio_run_append(old, &out)) return false;
            continue;
        }

        uint64_t first = old->start < start ? start : old->start;
        uint64_t last = old->end > end ? end : old->end;
        if (cursor < first) {
            if (!mmio_append_new_range(cursor, first, permanent, policy, &out)) return false;
        }
        if (old->start < first) {
            struct mmio_run prefix = *old;
            prefix.end = first;
            if (!mmio_run_append(&prefix, &out)) return false;
        }

        struct mmio_run overlap = *old;
        overlap.start = first;
        overlap.end = last;
        if (overlap.policy != (uint32_t)policy) return false;
        if (permanent) {
            overlap.permanent = 1;
        } else {
            if (overlap.refs == UINT32_MAX) return false;
            ++overlap.refs;
        }
        if (!mmio_run_append(&overlap, &out)) return false;

        if (last < old->end) {
            struct mmio_run suffix = *old;
            suffix.start = last;
            if (!mmio_run_append(&suffix, &out)) return false;
        }
        cursor = last;
    }
    if (cursor < end && !mmio_append_new_range(cursor, end, permanent, policy, &out)) return false;
    *count = out;
    return true;
}

/** @brief Build a release result without changing the live registry.
 * @param start Inclusive aligned range start.
 * @param end Exclusive aligned range end.
 * @param count Output candidate run count.
 * @return False only when the bounded workspace cannot represent the result.
 * Last-reference pages leave the bounded run table; independent page-sized
 * DEVICE claims retain their own deferred original attributes instead.
 */
static bool mmio_plan_release(uint64_t start, uint64_t end, uint32_t *count)
{
    uint32_t out = 0;
    for (uint32_t i = 0; i < mmio_run_count; ++i) {
        const struct mmio_run *old = &mmio_runs[i];
        if (old->end <= start || old->start >= end) {
            if (!mmio_run_append(old, &out)) return false;
            continue;
        }

        uint64_t first = old->start < start ? start : old->start;
        uint64_t last = old->end > end ? end : old->end;
        if (old->start < first) {
            struct mmio_run prefix = *old;
            prefix.end = first;
            if (!mmio_run_append(&prefix, &out)) return false;
        }
        struct mmio_run overlap = *old;
        overlap.start = first;
        overlap.end = last;
        if (overlap.refs) --overlap.refs;
        if (overlap.refs || overlap.permanent) {
            if (!mmio_run_append(&overlap, &out)) return false;
        }
        if (last < old->end) {
            struct mmio_run suffix = *old;
            suffix.start = last;
            if (!mmio_run_append(&suffix, &out)) return false;
        }
    }
    *count = out;
    return true;
}

/** @brief Prepare a private lease-table update before PTE attributes change.
 * @param start Inclusive aligned range start.
 * @param end Exclusive aligned range end.
 * @param acquire True to add a lease; false to release its exact matching range.
 * @param count Output candidate lease count.
 * @return False on capacity/refcount exhaustion or unmatched release.
 */
static bool mmio_plan_lease(uint64_t start, uint64_t end, bool acquire,
                            uint32_t *count)
{
    for (uint32_t i = 0; i < mmio_lease_count; ++i) mmio_lease_work[i] = mmio_leases[i];
    uint32_t found = UINT32_MAX;
    for (uint32_t i = 0; i < mmio_lease_count; ++i)
        if (mmio_lease_work[i].start == start && mmio_lease_work[i].end == end) {
            found = i;
            break;
        }
    uint32_t out = mmio_lease_count;
    if (acquire) {
        if (found != UINT32_MAX) {
            if (mmio_lease_work[found].refs == UINT32_MAX) return false;
            ++mmio_lease_work[found].refs;
        } else {
            if (out >= MMIO_LEASE_MAX) return false;
            mmio_lease_work[out++] = (struct mmio_lease){start, end, 1};
        }
    } else {
        if (found == UINT32_MAX) return false;
        if (--mmio_lease_work[found].refs == 0) {
            for (uint32_t i = found + 1; i < out; ++i)
                mmio_lease_work[i - 1] = mmio_lease_work[i];
            --out;
        }
    }
    *count = out;
    return true;
}

/** @brief Count unique live lease endpoints that would split an existing run.
 * @param runs Candidate sorted run table.
 * @param run_count Candidate run count.
 * @param leases Candidate live lease table.
 * @param lease_count Candidate live lease count.
 * @return Number of additional run slots needed to represent all endpoints.
 */
static uint32_t mmio_missing_boundaries(const struct mmio_run *runs, uint32_t run_count,
                                        const struct mmio_lease *leases, uint32_t lease_count)
{
    uint32_t missing = 0;
    for (uint32_t i = 0; i < lease_count; ++i) {
        uint64_t endpoints[2] = {leases[i].start, leases[i].end};
        for (uint32_t side = 0; side < 2; ++side) {
            uint64_t point = endpoints[side];
            bool inside = false, seen = false;
            for (uint32_t r = 0; r < run_count; ++r) {
                if (point == runs[r].start || point == runs[r].end) break;
                if (point > runs[r].start && point < runs[r].end) { inside = true; break; }
                if (runs[r].start > point) break;
            }
            if (!inside) continue;
            for (uint32_t j = 0; j <= i && !seen; ++j) {
                uint32_t limit = j == i ? side : 2;
                for (uint32_t previous = 0; previous < limit; ++previous) {
                    uint64_t value = previous == 0 ? leases[j].start : leases[j].end;
                    if (value == point) { seen = true; break; }
                }
            }
            if (!seen) ++missing;
        }
    }
    return missing;
}

/** @brief Check whether candidate runs plus reserved lease split points fit.
 * @return True if every currently live lease can still be released safely.
 */
static bool mmio_registry_fits(uint32_t run_count, uint32_t lease_count)
{
    if (run_count > MMIO_RUN_MAX) return false;
    uint32_t missing = mmio_missing_boundaries(mmio_work, run_count,
                                                mmio_lease_work, lease_count);
    return missing <= MMIO_RUN_MAX - run_count;
}

/** @brief Validate a page-aligned range without allowing end-address wrap.
 */
static bool mmio_valid_aligned_range(uint64_t phys, uint64_t len)
{
    return len && !(phys & (PAGE_SIZE - 1)) && !(len & (PAGE_SIZE - 1)) &&
           len <= UINT64_MAX - phys && paging_kernel_direct_map_range(phys, len);
}

/** @brief Verify that every leaf in a range is already allocated.
 * @param start Inclusive aligned range start.
 * @param end Exclusive aligned range end.
 * @return True when no later PTE update can allocate or fail.
 */
static bool mmio_verify_leaves(uint64_t start, uint64_t end)
{
    for (uint64_t p = start; p < end; p += PAGE_SIZE)
        if (!mmio_existing_leaf(p)) return false;
    return true;
}

/** @brief Check whether a page belongs to one explicit framebuffer reservation.
 * @param page Aligned physical page. @param start Raw display physical start.
 * @param bytes Display reservation bytes.
 * @return True when the complete page is within the page-rounded reservation.
 */
static bool mmio_display_page(uint64_t page, uint64_t start, uint64_t bytes)
{
    if (!start || !bytes || bytes > UINT64_MAX - start ||
        start + bytes > UINT64_MAX - (PAGE_SIZE - 1)) return false;
    uint64_t first = start & ~(PAGE_SIZE - 1);
    uint64_t end = (start + bytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    return page >= first && page < end;
}

/** @brief Prevent cache conversion of ordinary RAM through a device claim.
 * @param start Aligned physical start. @param end Exclusive aligned end.
 * @param permanent True for a bootstrap display reservation.
 * @param policy Requested cache policy.
 * @return True when every RAM page is an explicitly reserved UC display page;
 * later leases additionally require its existing permanent UC claim.
 * Caller holds mmio_lock; topology type does not imply reservation ownership.
 */
static bool mmio_ram_authorized(uint64_t start, uint64_t end, bool permanent,
                                enum mmio_cache_policy policy)
{
    const struct framebuffer *display = framebuffer_get();
    for (uint64_t page = start; page < end; page += PAGE_SIZE) {
        if (!mm_phys_is_ram(page, PAGE_SIZE)) continue;
        if (policy != MMIO_CACHE_POLICY_UC || !display ||
            (!mmio_display_page(page, display->reservation_start, display->reservation_bytes) &&
             !mmio_display_page(page, display->auxiliary_reservation_start,
                                display->auxiliary_reservation_bytes))) return false;
        if (!permanent) {
            bool claimed = false;
            for (uint32_t i = 0; i < mmio_run_count; ++i)
                if (mmio_runs[i].start <= page && mmio_runs[i].end > page &&
                    mmio_runs[i].permanent && mmio_runs[i].policy == MMIO_CACHE_POLICY_UC)
                    claimed = true;
            if (!claimed) return false;
        }
    }
    return true;
}

/** @brief Set precise device-page UC/NX attributes and claim mapping references.
 * @param phys Page-aligned physical base; BAR validation belongs to PCI service.
 * @param len Page-aligned nonzero length, bounded to the shared direct map.
 * @param permanent Nonzero for bootstrap compatibility mappings.
 * @return True on success, false on cache-policy conflict, malformed range,
 * capacity, allocation failure or NX absence.
 * Task context, execution transaction or pre-SMP boot; never from IRQ. The
 * sorted interval registry preserves original flags and coalesces identical
 * runs; page-table splits may remain after a failed preflight.
 */
static bool mmio_acquire(uint64_t phys, uint64_t len, bool permanent,
                         enum mmio_cache_policy policy)
{
    if (!nx_enabled || !mmio_valid_aligned_range(phys, len)) return false;
    uint64_t end = phys + len;
    raw_spin_lock(&mmio_lock);
    uint64_t cache = mmio_policy_flags(policy);
    if (!cache_claim_compatible(phys,end,cache)) {
        raw_spin_unlock(&mmio_lock);
        return false;
    }
    if (!mmio_ram_authorized(phys, end, permanent, policy)) {
        raw_spin_unlock(&mmio_lock);
        return false;
    }
    uint32_t lease_count = mmio_lease_count;
    if (permanent) {
        for (uint32_t i = 0; i < mmio_lease_count; ++i) mmio_lease_work[i] = mmio_leases[i];
    } else if (!mmio_plan_lease(phys, end, true, &lease_count)) {
        raw_spin_unlock(&mmio_lock);
        return false;
    }

    /* Split all required PDEs before recording ownership or changing flags. */
    for (uint64_t p = phys; p < end; p += PAGE_SIZE) if (!mmio_leaf(p)) {
        smp_flush_user_tlb();
        raw_spin_unlock(&mmio_lock);
        return false;
    }
    uint32_t run_count = 0;
    if (!mmio_plan_acquire(phys, end, permanent, policy, &run_count) ||
        !mmio_registry_fits(run_count, lease_count) || !mmio_verify_leaves(phys, end)) {
        smp_flush_user_tlb();
        raw_spin_unlock(&mmio_lock);
        return false;
    }

    for (uint64_t p = phys; p < end; p += PAGE_SIZE) {
        uint64_t *pte = mmio_existing_leaf(p);
        *pte = (*pte & ~(RELIEFNT_PAGE_PAT|RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD)) |
               cache | RELIEFNT_PAGE_NOEXEC;
        mmio_update_low_alias(p, *pte);
    }
    for (uint32_t i = 0; i < run_count; ++i) mmio_runs[i] = mmio_work[i];
    mmio_run_count = run_count;
    if (!permanent) {
        for (uint32_t i = 0; i < lease_count; ++i) mmio_leases[i] = mmio_lease_work[i];
        mmio_lease_count = lease_count;
    }
    smp_flush_user_tlb();
    raw_spin_unlock(&mmio_lock);
    return true;
}

/** @brief Reclassify one unleased permanent UC aperture during BSP bootstrap.
 * @param phys Aligned device start. @param len Aligned, nonzero extent.
 * @return True on a complete registry/PTE transition; false before any changes
 * on malformed input, RAM, PAT absence, live aliases/leases or capacity failure.
 * Boot only before user roots/APs. All page-table leaves must already exist;
 * the first attempt seals admission. Caches and both kernel aliases transition
 * under the MMIO lock with IRQs masked; no allocation or callback occurs.
 */
bool paging_mmio_writecombine_boot(uint64_t phys,uint64_t len)
{
    if (__atomic_exchange_n(&mmio_boot_retype_closed,true,__ATOMIC_ACQ_REL) ||
        !arch_pat_writecombine_ready() || !nx_enabled ||
        !mmio_valid_aligned_range(phys,len)) return false;
    unsigned long flags;
    uint64_t end=phys+len, cursor=phys;
    local_irq_save(flags);
    raw_spin_lock(&mmio_lock);
    bool valid=cache_claim_compatible(phys,end,RELIEFNT_PAGE_PAT);
    uint32_t count=0;
    for (uint64_t p=phys;valid && p<end;p+=PAGE_SIZE) {
        uint64_t *pte=mmio_existing_leaf(p);
        uint64_t entry=pte ? *pte : 0;
        uint64_t cache=RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD|RELIEFNT_PAGE_PAT;
        valid=!mm_phys_is_ram(p,PAGE_SIZE) && pte &&
            (entry&RELIEFNT_PHYS_ADDR_MASK)==p &&
            (entry&(RELIEFNT_PAGE_PRESENT|RELIEFNT_PAGE_WRITABLE|RELIEFNT_PAGE_USER))==
                (RELIEFNT_PAGE_PRESENT|RELIEFNT_PAGE_WRITABLE) &&
            (entry&cache)==(RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD);
    }
    for (uint32_t i=0;valid && i<mmio_run_count;++i) {
        const struct mmio_run *old=&mmio_runs[i];
        if (old->end<=phys || old->start>=end) {
            valid=mmio_run_append(old,&count);continue;
        }
        uint64_t first=old->start>phys ? old->start : phys;
        uint64_t last=old->end<end ? old->end : end;
        if (first!=cursor || old->refs || !old->permanent ||
            old->policy!=MMIO_CACHE_POLICY_UC) { valid=false;break; }
        struct mmio_run part=*old;
        if (old->start<first) {
            part.end=first;
            if (!mmio_run_append(&part,&count)) { valid=false;break; }
        }
        part=*old;part.start=first;part.end=last;part.policy=MMIO_CACHE_POLICY_WC;
        if (!mmio_run_append(&part,&count)) { valid=false;break; }
        if (last<old->end) {
            part=*old;part.start=last;
            if (!mmio_run_append(&part,&count)) { valid=false;break; }
        }
        cursor=last;
    }
    if (valid && cursor==end) {
        arch_pat_flush_boot();
        for (uint64_t p=phys;p<end;p+=PAGE_SIZE) {
            uint64_t *pte=mmio_existing_leaf(p);
            *pte=(*pte & ~(RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD|RELIEFNT_PAGE_PAT)) |
                RELIEFNT_PAGE_PAT|RELIEFNT_PAGE_NOEXEC;
            mmio_update_low_alias(p,*pte);
        }
        for (uint32_t i=0;i<count;++i)mmio_runs[i]=mmio_work[i];
        mmio_run_count=count;
        smp_flush_user_tlb();
        arch_pat_flush_boot();
    } else valid=false;
    raw_spin_unlock(&mmio_lock);
    local_irq_restore(flags);
    return valid;
}

/** @brief Confirm complete permanent WC coverage without retyping live aliases.
 * @param phys Aligned physical start. @param len Nonzero aligned extent.
 * @return True only when every byte remains a permanently retained WC claim.
 * Task/boot context, MMIO policy lock only; no allocation, I/O or mutation.
 */
bool paging_mmio_writecombined(uint64_t phys,uint64_t len)
{
    if(!mmio_valid_aligned_range(phys,len))return false;
    uint64_t end=phys+len,cursor=phys;
    raw_spin_lock(&mmio_lock);
    for(uint32_t i=0;i<mmio_run_count && cursor<end;++i) {
        const struct mmio_run *run=&mmio_runs[i];
        if(run->end<=cursor)continue;
        if(run->start>cursor || !run->permanent || run->policy!=MMIO_CACHE_POLICY_WC)break;
        cursor=run->end<end ? run->end : end;
    }
    raw_spin_unlock(&mmio_lock);
    return cursor==end;
}
/** @brief Claim a precise shared UC/NX device mapping.
 * @param phys Aligned physical device base, validated against PCI BAR by caller.
 * @param len Aligned mapping length.
 * @return True on success. Task context under execution transaction/pre-SMP;
 * caller owns one reference per page and must release it after device quiescence.
 */
bool paging_acquire_mmio(uint64_t phys, uint64_t len)
{
    return mmio_acquire(phys, len, false, MMIO_CACHE_POLICY_UC);
}
/** @brief Drop owned mapping references and restore the last owner's attributes.
 * @param phys Page-aligned base of a previously acquired mapping.
 * @param len Page-aligned length, matched exactly by the resource owner.
 * @return None. Task context under execution transaction/pre-SMP, no callback.
 * Flushes all online CPU TLBs before return; shared split tables stay kernel-owned.
 * Each retained DEVICE page carries its own original flags until its last
 * overlapping claim; unowned pages restore during this release.
 */
void paging_release_mmio(uint64_t phys, uint64_t len)
{
    if (!mmio_valid_aligned_range(phys, len)) return;
    uint64_t end = phys + len;
    raw_spin_lock(&mmio_lock);
    uint32_t lease_count;
    if (!mmio_plan_lease(phys, end, false, &lease_count)) {
        raw_spin_unlock(&mmio_lock);
        return;
    }
    uint32_t run_count = 0;
    if (!mmio_plan_release(phys, end, &run_count) ||
        !mmio_registry_fits(run_count, lease_count)) {
        raw_spin_unlock(&mmio_lock);
        return;
    }

    for (uint32_t i = 0; i < mmio_run_count; ++i) {
        const struct mmio_run *run = &mmio_runs[i];
        if (run->refs != 1 || run->permanent || run->end <= phys || run->start >= end) continue;
        uint64_t first = run->start < phys ? phys : run->start;
        uint64_t last = run->end > end ? end : run->end;
        if (!mmio_verify_leaves(first, last)) {
            raw_spin_unlock(&mmio_lock);
            return;
        }
    }
    for (uint32_t i = 0; i < mmio_run_count; ++i) {
        const struct mmio_run *run = &mmio_runs[i];
        if (run->refs != 1 || run->permanent || run->end <= phys || run->start >= end) continue;
        uint64_t first = run->start < phys ? phys : run->start;
        uint64_t last = run->end > end ? end : run->end;
        for (uint64_t p = first; p < last; p += PAGE_SIZE) {
            /* Direct claims are page-sized, so each overlapping owner can
             * preserve this original leaf without delaying an unrelated page. */
            struct cache_query query={.start=p,.end=p+PAGE_SIZE,
                .original=run->original_flags,.kind=CACHE_QUERY_DEFER};
            cache_tree_query(cache_claim_tree,&query);
            if(query.found)continue;
            uint64_t *pte = mmio_existing_leaf(p);
            *pte = (p & RELIEFNT_PHYS_ADDR_MASK) | run->original_flags;
            mmio_update_low_alias(p, *pte);
        }
    }
    for (uint32_t i = 0; i < run_count; ++i) mmio_runs[i] = mmio_work[i];
    mmio_run_count = run_count;
    for (uint32_t i = 0; i < lease_count; ++i) mmio_leases[i] = mmio_lease_work[i];
    mmio_lease_count = lease_count;
    smp_flush_user_tlb();
    raw_spin_unlock(&mmio_lock);
}

/** @brief Retire a physical policy claim after its owner's aliases are gone.
 * @param claim Acquired owner-embedded node; inactive/NULL is a no-op.
 * The MMIO lock serializes unlink with new claimants and PCI lease release.
 * Deferred direct-map attributes restore only for this now-unowned page and
 * only if no PCI/permanent run has since acquired it; backing is untouched.
 */
void paging_cache_claim_release(struct paging_cache_claim *claim)
{
    if(!claim)return;
    raw_spin_lock(&mmio_lock);
    if(!claim->active || !claim->previous || *claim->previous!=claim) {
        raw_spin_unlock(&mmio_lock);return;
    }
    struct paging_cache_claim old=*claim;
    cache_claim_tree=cache_tree_remove(cache_claim_tree,claim);
    *claim->previous=claim->next;
    if(claim->next)claim->next->previous=claim->previous;
    *claim=(struct paging_cache_claim){0};
    if(old.restore_pending) {
        bool retained=cache_claim_overlaps(old.start,old.end);
        for(uint32_t i=0;i<mmio_run_count && !retained;++i)
            if(mmio_runs[i].start<old.end && old.start<mmio_runs[i].end)retained=true;
        if(!retained) {
            uint64_t *pte=mmio_existing_leaf(old.start);
            if(pte) {
                *pte=(old.start&RELIEFNT_PHYS_ADDR_MASK)|old.restore_flags;
                mmio_update_low_alias(old.start,*pte);
                smp_flush_user_tlb();
            }
        }
    }
    raw_spin_unlock(&mmio_lock);
}
/** @brief Preserve bootstrap MMIO validation API with precise permanent UC/NX.
 * @param phys Physical device start; covering pages are rounded outward.
 * @param len Nonzero byte length; must not wrap or exceed direct map.
 * @return True on success. Execution transaction/pre-SMP only; no ownership
 * transfer. Repeated compatibility validation never adds owned references.
 */
bool paging_mmio_uncached(uint64_t phys, uint64_t len)
{
    if (!len || len > UINT64_MAX - phys || !paging_kernel_direct_map_range(phys, len)) return false;
    uint64_t byte_end = phys + len;
    if (byte_end > UINT64_MAX - (PAGE_SIZE - 1)) return false;
    uint64_t start = phys & ~(PAGE_SIZE - 1);
    uint64_t end = (byte_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    return end > start && mmio_acquire(start, end - start, true, MMIO_CACHE_POLICY_UC);
}

/** @brief Pin an exact page-aligned default-cache device aperture WB/NX.
 * @param phys Page-aligned physical base.
 * @param len Page-aligned nonzero bytes.
 * @return True after an idempotent permanent claim; false if any PTE already
 * is not a present writable supervisor identity mapping with default-cache
 * attributes, a UC interval overlaps, NX is unavailable, or validation and
 * bounded registry planning fail. Pages are never changed before the complete
 * policy/range plan is valid. Task context after device quiescence.
 */
bool paging_mmio_writeback_nx(uint64_t phys, uint64_t len)
{
    return mmio_acquire(phys, len, true, MMIO_CACHE_POLICY_WB);
}

/** @brief Allocate one zeroed page-table page and return its physical address.
 * @return Physical page address, or zero when the allocator is exhausted.
 */
static uint64_t alloc_table(void)
{
    return mm_alloc_accounted_page(NULL, MEMCG_PAGETABLE);
}

/** @brief Resolve a page-table entry's physical address through the kernel alias.
 * @param entry Present non-leaf entry.
 * @return Mapped table pointer, or NULL when outside the direct-map resource.
 */
static uint64_t *table_from_entry(uint64_t entry)
{
    if (!(entry & RELIEFNT_PAGE_PRESENT)) return NULL;
    return (uint64_t *)mm_phys_to_virt(entry & RELIEFNT_PHYS_ADDR_MASK);
}

/** @brief Return true when a user address is in the supported low canonical range.
 * @param address Virtual byte address.
 * @return True for a non-reserved low-half address below USER_TOP.
 */
static bool user_address_valid(uint64_t address)
{
    return address >= RELIEFNT_USER_BASE && address < RELIEFNT_USER_TOP &&
           !(address >= RELIEFNT_KERNEL_HOLE_START &&
             address < RELIEFNT_KERNEL_HOLE_END);
}

/** @brief Return the user leaf table for an address without allocating.
 * @param as Address space being inspected.
 * @param address Low canonical virtual address.
 * @return PTE pointer or NULL for a missing, large, or inaccessible path.
 */
static uint64_t *address_space_pte(const struct mm_struct *as, uint64_t address)
{
    if (!as || !as->pgd || !user_address_valid(address)) return NULL;
    uint32_t pml4_index = (uint32_t)((address >> 39) & 511u);
    uint32_t pdpt_index = (uint32_t)((address >> 30) & 511u);
    uint32_t pd_index = (uint32_t)((address >> 21) & 511u);
    uint64_t pml4e = as->pgd[pml4_index];
    uint64_t *pdpt = table_from_entry(pml4e);
    if (!pdpt || !(pml4e & RELIEFNT_PAGE_USER)) return NULL;
    uint64_t pdpte = pdpt[pdpt_index];
    if (!(pdpte & RELIEFNT_PAGE_PRESENT) || (pdpte & PAGE_SIZE_FLAG) ||
        !(pdpte & RELIEFNT_PAGE_USER)) return NULL;
    uint64_t *pd = table_from_entry(pdpte);
    if (!pd) return NULL;
    uint64_t pde = pd[pd_index];
    if (!(pde & RELIEFNT_PAGE_PRESENT) || (pde & PAGE_SIZE_FLAG) ||
        !(pde & RELIEFNT_PAGE_USER)) return NULL;
    uint64_t *pt = table_from_entry(pde);
    if (!pt) return NULL;
    return &pt[(address >> 12) & 511u];
}

/** @brief Classify one user leaf without treating its swap marker as a PFN.
 * @param as Caller-stabilized address space, nullable.
 * @param va User byte address. @return Leaf kind, or EMPTY for invalid input.
 */
enum paging_user_entry_kind paging_user_entry_kind(const struct mm_struct *as,
                                                   uint64_t va)
{
    uint64_t *pte = address_space_pte(as, va);
    uint64_t entry = pte ? *pte : 0;
    if (!(entry & RELIEFNT_PAGE_USER)) return PAGING_USER_ENTRY_EMPTY;
    if (entry & RELIEFNT_PAGE_PRESENT) return PAGING_USER_ENTRY_RESIDENT;
    if (entry & RELIEFNT_PAGE_SWAP) return PAGING_USER_ENTRY_SWAP;
    if (entry & RELIEFNT_PAGE_PROTNONE) return PAGING_USER_ENTRY_PROTNONE;
    return PAGING_USER_ENTRY_EMPTY;
}

/** @brief Inspect one resident candidate or advance over one missing branch.
 * @param as Execution-owned user root. @param cursor Aligned in/out position.
 * @param page Receives a candidate address. @return Two candidate, one skip,
 * zero complete/invalid; at most four hierarchy entries are examined per call.
 */
int paging_user_pressure_step(struct mm_struct *as, uint64_t *cursor, uint64_t *page)
{
    if (!as || !as->pgd || !cursor || !page || (*cursor & (PAGE_SIZE - 1)) ||
        *cursor < RELIEFNT_USER_BASE || *cursor >= RELIEFNT_USER_TOP) return 0;
    uint64_t va = *cursor;
    if (va >= RELIEFNT_KERNEL_HOLE_START && va < RELIEFNT_KERNEL_HOLE_END) {
        *cursor = RELIEFNT_KERNEL_HOLE_END;
        return 1;
    }
    static const uint8_t shifts[] = {39, 30, 21};
    uint64_t *table = as->pgd;
    for (unsigned level = 0; level < 3; ++level) {
        uint64_t entry = table[(va >> shifts[level]) & 511u];
        uint64_t required = RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER |
                            RELIEFNT_PAGE_TABLE_OWNED;
        uint64_t *child = NULL;
        if ((entry & required) == required &&
            (level == 0 || !(entry & PAGE_SIZE_FLAG))) child = table_from_entry(entry);
        if (!child) {
            uint64_t span = 1ULL << shifts[level];
            uint64_t next = (va & ~(span - 1)) + span;
            *cursor = next < RELIEFNT_USER_TOP ? next : RELIEFNT_USER_TOP;
            return 1;
        }
        table = child;
    }
    uint64_t entry = table[(va >> 12) & 511u];
    *cursor = va + PAGE_SIZE;
    if ((entry & RELIEFNT_PAGE_USER) && (entry & RELIEFNT_PAGE_BACKED) &&
        !(!(entry & RELIEFNT_PAGE_PRESENT) && (entry & RELIEFNT_PAGE_SWAP))) {
        *page = va;
        return 2;
    }
    return 1;
}

/** @brief Search one owned page-table level for its first backed user leaf.
 * @param table Table page at @p level; borrowed through the kernel direct map.
 * @param level 0 for PML4, 1 for PDPT, 2 for PD, or 3 for PT.
 * @param base Virtual base address covered by @p table.
 * @param start Inclusive search start.
 * @param end Exclusive search end.
 * @param out_page Required output for a found page-aligned user address.
 * @param out_phys Optional output for the mapped physical page.
 * @param out_flags Optional output for the full leaf flags.
 * @param include_swap Include nonresident swap leaves when true.
 * @return True when a backed user page was found; false otherwise.
 * Branches are visited in virtual-address order, and absent or shared kernel
 * branches are skipped without scanning their virtual coverage.
 */
static bool find_user_leaf_in_table(const uint64_t *table, uint32_t level,
                                    uint64_t base, uint64_t start, uint64_t end,
                                    uint64_t *out_page, uint64_t *out_phys,
                                    uint64_t *out_flags, bool include_swap)
{
    static const uint8_t index_shifts[] = {39, 30, 21, 12};
    uint32_t shift;
    uint64_t entry_span;
    uint64_t table_end;
    uint64_t first;
    uint64_t last;
    if (!table || level > 3 || start >= end) return false;
    shift = index_shifts[level];
    entry_span = 1ULL << shift;
    table_end = base + (entry_span << 9);
    if (start >= table_end || end <= base) return false;
    first = start <= base ? 0 : (start - base) >> shift;
    last = end - 1 <= base ? 0 : (end - 1 - base) >> shift;
    if (first > 511) return false;
    if (last > 511) last = 511;
    for (uint64_t index = first; index <= last; ++index) {
        uint64_t entry = table[index];
        uint64_t child_base = base + (index << shift);
        if (level < 3) {
            uint64_t *child;
            if ((entry & (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER |
                          RELIEFNT_PAGE_TABLE_OWNED)) !=
                (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER |
                 RELIEFNT_PAGE_TABLE_OWNED) || (entry & PAGE_SIZE_FLAG))
                continue;
            child = table_from_entry(entry);
            if (child && find_user_leaf_in_table(child, level + 1, child_base,
                                                 start, end, out_page, out_phys,
                                                 out_flags, include_swap)) return true;
            continue;
        }
        bool swapped = !(entry & RELIEFNT_PAGE_PRESENT) && (entry & RELIEFNT_PAGE_SWAP);
        if (!(entry & RELIEFNT_PAGE_USER) ||
            (swapped ? !include_swap : !(entry & RELIEFNT_PAGE_BACKED))) continue;
        if (child_base < start || child_base >= end) continue;
        *out_page = child_base;
        if (out_phys) *out_phys = swapped ? 0 : entry & RELIEFNT_PHYS_ADDR_MASK;
        if (out_flags) *out_flags = entry & ~RELIEFNT_PHYS_ADDR_MASK;
        return true;
    }
    return false;
}

/** @brief Find the first mapped user PTE in a validated address-space interval.
 * @param as Address space whose private user hierarchy is searched.
 * @param start Inclusive user address.
 * @param end Exclusive end no greater than USER_TOP.
 * @param out_page Required output for the aligned virtual page.
 * @param out_phys Optional output for the physical leaf page.
 * @param out_flags Optional output for all leaf attributes.
 * @return True when a user leaf owns backing in the range; false when empty
 *         or invalid. Only allocated table branches are traversed.
 */
bool address_space_user_page_next(const struct mm_struct *as, uint64_t start,
                                  uint64_t end, uint64_t *out_page,
                                  uint64_t *out_phys, uint64_t *out_flags)
{
    if (!as || !as->pgd || !out_page || start < RELIEFNT_USER_BASE ||
        start >= end || end > RELIEFNT_USER_TOP)
        return false;
    return find_user_leaf_in_table(as->pgd, 0, 0, start, end, out_page,
                                   out_phys, out_flags, false);
}

/** @brief Find the first resident or swapped user leaf in an owned sparse tree.
 * @param as Caller-stabilized address space. @param start Inclusive user address.
 * @param end Exclusive user address. @param out_page Required aligned address.
 * @param out_phys Optional PFN output, zero for swap. @param out_flags Optional flags.
 * @return True on a found leaf, false for an empty range or invalid input.
 */
bool address_space_user_entry_next(const struct mm_struct *as, uint64_t start,
                                   uint64_t end, uint64_t *out_page,
                                   uint64_t *out_phys, uint64_t *out_flags)
{
    if (!as || !as->pgd || !out_page || start < RELIEFNT_USER_BASE ||
        start >= end || end > RELIEFNT_USER_TOP)
        return false;
    return find_user_leaf_in_table(as->pgd, 0, 0, start, end, out_page,
                                   out_phys, out_flags, true);
}

/** @brief Check a valid interval for any backed user leaf.
 * @param as Address space whose private user hierarchy is searched.
 * @param start Inclusive user address.
 * @param end Exclusive end no greater than USER_TOP.
 * @return True when no backed leaf exists; false for an occupied or invalid range.
 */
bool address_space_user_range_free(const struct mm_struct *as, uint64_t start,
                                   uint64_t end)
{
    uint64_t page;
    if (start < RELIEFNT_KERNEL_HOLE_END && end > RELIEFNT_KERNEL_HOLE_START)
        return false;
    return !address_space_user_entry_next(as, start, end, &page, NULL, NULL);
}

/** @brief Copy a physical page table into another allocated page.
 * @param destination New zeroed table page.
 * @param source Existing table entry, or zero for an empty table.
 * @return True after the table is reachable through the direct map.
 */
static bool copy_table_entries(uint64_t *destination, uint64_t source)
{
    uint64_t *source_table;
    if (!destination) return false;
    if (!(source & RELIEFNT_PAGE_PRESENT)) {
        for (uint32_t i = 0; i < 512; ++i) destination[i] = 0;
        return true;
    }
    source_table = table_from_entry(source);
    if (!source_table) return false;
    for (uint32_t i = 0; i < 512; ++i) destination[i] = source_table[i];
    return true;
}

/** @brief Split a 1 GiB leaf into equivalent 2 MiB PDEs.
 * @param destination Newly allocated page-directory page.
 * @param large_entry Existing 1 GiB leaf.
 */
static void split_1g_leaf(uint64_t *destination, uint64_t large_entry)
{
    const uint64_t base_mask = 0x000fffffc0000000ULL;
    uint64_t base = large_entry & base_mask;
    uint64_t flags = large_entry & ~RELIEFNT_PHYS_ADDR_MASK;
    bool large_pat = (large_entry & (1ULL << 12)) != 0;
    flags |= PAGE_SIZE_FLAG;
    if (large_pat) flags |= (1ULL << 12);
    for (uint32_t i = 0; i < 512; ++i)
        destination[i] = (base + (uint64_t)i * PAGE_SIZE_2M) | flags;
}

/** @brief Split a 2 MiB leaf into equivalent 4 KiB PTEs.
 * @param destination Newly allocated page-table page.
 * @param large_entry Existing 2 MiB leaf.
 */
static void split_2m_leaf(uint64_t *destination, uint64_t large_entry)
{
    const uint64_t base_mask = 0x000fffffffe00000ULL;
    uint64_t base = large_entry & base_mask;
    uint64_t flags = large_entry & ~RELIEFNT_PHYS_ADDR_MASK;
    bool large_pat = (large_entry & (1ULL << 12)) != 0;
    flags &= ~PAGE_SIZE_FLAG;
    if (large_pat) flags |= RELIEFNT_PAGE_PAT;
    for (uint32_t i = 0; i < 512; ++i)
        destination[i] = (base + (uint64_t)i * PAGE_SIZE) | flags;
}

/** @brief Record one confirmed ordinary allocation failure for fork recovery.
 * @param exhausted Optional failure output. @param free_pages Optional snapshot
 * of total free pages at failure. Does not allocate, block or change ownership.
 */
static void fork_cow_note_allocation_failure(bool *exhausted, uint64_t *free_pages)
{
    if (exhausted) *exhausted = true;
    if (free_pages) *free_pages = mm_free_memory_kib() / 4;
}

/** @brief Ensure one private child table exists in a transaction's staged tree.
 * @param parent Parent table. @param parent_level Level 0, 1 or 2.
 * @param index Entry index. @param exhausted Optional allocation-failure hint.
 * @param free_pages Optional total-free snapshot at failure.
 * @return Private child table pointer, or NULL after freeing failed allocation.
 */
static uint64_t *ensure_staged_child(uint64_t *parent, uint32_t parent_level,
                                     uint32_t index, bool *exhausted, uint64_t *free_pages)
{
    uint64_t old_entry = parent[index];
    uint64_t *child;
    uint64_t phys;
    bool large = (old_entry & RELIEFNT_PAGE_PRESENT) &&
                 parent_level != 0 && (old_entry & PAGE_SIZE_FLAG);
    if ((old_entry & (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED |
                      RELIEFNT_PAGE_TABLE_STAGED)) ==
        (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED |
         RELIEFNT_PAGE_TABLE_STAGED) && !large) {
        return table_from_entry(old_entry);
    }
    phys = alloc_table();
    if (!phys) {
        fork_cow_note_allocation_failure(exhausted, free_pages);
         return NULL;
    }
    child = (uint64_t *)mm_phys_to_virt(phys);
    if (!child) {

        mm_free_page(phys);
        return NULL;
    }
    if ((old_entry & RELIEFNT_PAGE_PRESENT) && !large) {
        if (!copy_table_entries(child, old_entry)) {

            mm_free_page(phys);
            return NULL;
        }
    } else if (large && parent_level == 1) {
        split_1g_leaf(child, old_entry);
    } else if (large && parent_level == 2) {
        split_2m_leaf(child, old_entry);
    } else {
        for (uint32_t i = 0; i < 512; ++i) child[i] = 0;
    }
    parent[index] = phys | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE |
                    RELIEFNT_PAGE_USER | RELIEFNT_PAGE_TABLE_OWNED |
                    RELIEFNT_PAGE_TABLE_STAGED;
    /* Earlier staged copies retain all their other children, so only the
     * superseded table page itself is now unreachable. */
    if ((old_entry & RELIEFNT_PAGE_TABLE_STAGED) && !large)
        mm_free_page(old_entry & RELIEFNT_PHYS_ADDR_MASK);
    return child;
}

/** @brief Test whether all page-table levels for a 2 MiB region are already private.
 * @param root PML4 root to inspect.
 * @param address Any address in the region.
 * @return True when a private normal 4 KiB leaf table is ready.
 */
static bool user_region_prepared(uint64_t *root, uint64_t address)
{
    uint64_t pml4e = root[(address >> 39) & 511u];
    uint64_t *pdpt;
    uint64_t pdpte;
    uint64_t *pd;
    uint64_t pde;
    if ((pml4e & (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED)) !=
        (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED)) return false;
    pdpt = table_from_entry(pml4e);
    if (!pdpt) return false;
    pdpte = pdpt[(address >> 30) & 511u];
    if ((pdpte & (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED)) !=
        (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED) ||
        (pdpte & PAGE_SIZE_FLAG)) return false;
    pd = table_from_entry(pdpte);
    if (!pd) return false;
    pde = pd[(address >> 21) & 511u];
    if ((pde & (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED)) !=
        (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED) ||
        (pde & PAGE_SIZE_FLAG)) return false;
    return table_from_entry(pde) != NULL;
}

enum user_region_preparation {
    USER_REGION_READY,
    USER_REGION_NEEDS_STAGING,
    USER_REGION_FAILED,
};

/** @brief Prepare one 2 MiB region by publishing into an empty branch.
 * @param root Writer-owned root, or the root of a private faulting MM.
 * @param address Validated virtual address within the region.
 * @param exhausted Optional ordinary-allocation failure hint.
 * @param free_pages Optional free-page snapshot on allocation failure.
 * @return READY if the leaf table exists, NEEDS_STAGING for shared or large
 * ancestors, FAILED after freeing the whole unpublished chain on error.
 * Nothing reachable is replaced. A CPU cannot cache a translation through
 * the empty branch, so publishing it does not require a TLB rendezvous.
 */
static enum user_region_preparation prepare_empty_user_region(uint64_t *root,
                                                              uint64_t address,
                                                              bool *exhausted,
                                                              uint64_t *free_pages)
{
    static const unsigned shifts[] = {39, 30, 21};
    const uint64_t flags = RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE |
                           RELIEFNT_PAGE_USER | RELIEFNT_PAGE_TABLE_OWNED;
    uint64_t *table = root;
    for (unsigned level = 0; level < 3; ++level) {
        uint64_t *slot = &table[(address >> shifts[level]) & 511u];
        uint64_t entry = *slot;
        if (!entry) {
            uint64_t pages[3] = {0};
            uint64_t next = 0;
            for (unsigned index = 3; index-- > level;) {
                pages[index] = alloc_table();
                if (!pages[index]) {
                    fork_cow_note_allocation_failure(exhausted, free_pages);
                    goto rollback;
                }
                uint64_t *child = mm_phys_to_virt(pages[index]);
                if (!child) goto rollback;
                if (next) child[(address >> shifts[index + 1]) & 511u] = next;
                next = pages[index] | flags;
            }
            __atomic_store_n(slot, next, __ATOMIC_RELEASE);
            return USER_REGION_READY;
rollback:
            for (unsigned i = level; i < 3; ++i)
                if (pages[i]) mm_free_page(pages[i]);
            return USER_REGION_FAILED;
        }
        if ((entry & flags) != flags || (entry & PAGE_SIZE_FLAG))
            return USER_REGION_NEEDS_STAGING;
        table = table_from_entry(entry);
        if (!table) return USER_REGION_FAILED;
    }
    return USER_REGION_READY;
}

/** @brief Discard staged page-table pages after a failed range transaction.
 * @param entry Staged branch entry.
 * @param table_level Level of the table named by entry, in [1,3].
 */
static void discard_staged_branch(uint64_t entry, uint32_t table_level)
{
    uint64_t *table;
    if (!(entry & RELIEFNT_PAGE_TABLE_STAGED) ||
        !(entry & RELIEFNT_PAGE_PRESENT)) return;
    table = table_from_entry(entry);
    if (table && table_level < 3) {
        for (uint32_t i = 0; i < 512; ++i) {
            uint64_t child = table[i];
            if ((child & RELIEFNT_PAGE_TABLE_STAGED) &&
                !(child & PAGE_SIZE_FLAG))
                discard_staged_branch(child, table_level + 1);
        }
    }
    mm_free_page(entry & RELIEFNT_PHYS_ADDR_MASK);
}

/** @brief Remove staging metadata from newly published table branches.
 * @param parent Parent table whose entries are being visited.
 * @param parent_level Parent level, from 0 through 2.
 */
static void publish_staged_children(uint64_t *parent, uint32_t parent_level)
{
    if (parent_level >= 3) return;
    for (uint32_t i = 0; i < 512; ++i) {
        uint64_t entry = parent[i];
        if (!(entry & RELIEFNT_PAGE_TABLE_STAGED)) continue;
        parent[i] &= ~RELIEFNT_PAGE_TABLE_STAGED;
        if (!(parent_level != 0 && (entry & PAGE_SIZE_FLAG))) {
            uint64_t *child = table_from_entry(entry);
            if (child) publish_staged_children(child, parent_level + 1);
        }
    }
}

/** @brief Reclaim replaced owned table pages after the new root is globally visible.
 * @param old_entry Former branch entry.
 * @param new_entry Published branch entry at the same index.
 * @param table_level Level of the table referenced by old_entry.
 */
static void release_replaced_tables(uint64_t old_entry, uint64_t new_entry,
                                    uint32_t table_level)
{
    uint64_t old_phys = old_entry & RELIEFNT_PHYS_ADDR_MASK;
    uint64_t new_phys = new_entry & RELIEFNT_PHYS_ADDR_MASK;
    uint64_t *old_table;
    uint64_t *new_table = NULL;
    if (!(old_entry & RELIEFNT_PAGE_PRESENT) ||
        !(old_entry & RELIEFNT_PAGE_TABLE_OWNED) || old_phys == new_phys)
        return;
    old_table = table_from_entry(old_entry);
    if (!old_table) return;
    if ((new_entry & RELIEFNT_PAGE_PRESENT) &&
        (table_level >= 3 || !(new_entry & PAGE_SIZE_FLAG)))
        new_table = table_from_entry(new_entry);
    if (table_level < 3) {
        for (uint32_t i = 0; i < 512; ++i) {
            uint64_t old_child = old_table[i];
            if (old_child & PAGE_SIZE_FLAG) continue;
            release_replaced_tables(old_child, new_table ? new_table[i] : 0,
                                    table_level + 1);
        }
    }
    mm_free_page(old_phys);
}

/** @brief Create an empty user address space with the reserved low kernel window and canonical high-half kernel mappings.
 * @param as Output address space, initialized to zero on entry.
 * @param exhausted Optional allocation-failure hint. @param free_pages Optional
 * total-free snapshot for a failed root allocation.
 * @return True after allocating an independent PML4 root.
 * The bootstrap root maps much of low physical RAM as identity-mapped
 * supervisor pages, overlapping legal user addresses and blocking lazy
 * faults. User roots therefore inherit only the separately built supervisor
 * kernel-image window, plus canonical high-half mappings for kernel data and
 * the physical direct map. The first construction attempt also seals bootstrap
 * cache retyping before any independently retained user alias can exist.
 */
static bool address_space_create_internal(struct mm_struct *as, bool *exhausted,
                                          uint64_t *free_pages)
{
    __atomic_store_n(&mmio_boot_retype_closed,true,__ATOMIC_RELEASE);
    uint64_t phys;
    if (!as) return false;
    for (size_t i = 0; i < sizeof(*as); ++i) ((uint8_t *)as)[i] = 0;
    phys = alloc_table();
    if (!phys) {
        fork_cow_note_allocation_failure(exhausted, free_pages);
         return false;
    }
    as->pgd = (uint64_t *)mm_phys_to_virt(phys);
    if (!as->pgd) {

        mm_free_page(phys);
        as->pgd = NULL;
        return false;
    }
    for (uint32_t i = 0; i < 512; ++i) {
        if (i == 0) as->pgd[i] = kernel_hole_pml4e;
        else as->pgd[i] = i >= 256 ? kernel_pml4[i] : 0;
    }
    as->cr3 = phys;
    return true;
}

/** @brief Allocate a user root and permanently close bootstrap cache retyping.
 * @param as Required writable address-space descriptor.
 * @return True on construction, false on invalid output or allocation failure.
 * Execution-owned context; even an unsuccessful attempt seals the boot phase.
 */
bool address_space_create(struct mm_struct *as)
{
    return address_space_create_internal(as, NULL, NULL);
}

/** @brief Create child mappings with private page tables and shared COW backing.
 * @param source Existing parent address space.
 * @param destination Empty output address space.
 * @param allocation_exhausted Optional confirmed ordinary-allocation hint.
 * @param failure_free_pages Optional total-free snapshot at that failure.
 * @return True on a complete clone; failure destroys the child and leaves the
 *         parent PTEs unchanged.
 */
/* The hint is private to the unpublished fork transaction. */
static bool prepare_user_range_with_stage_hint(struct mm_struct *as, uint64_t start,
                                                uint64_t end, bool *allocation_exhausted,
                                                uint64_t *failure_free_pages);

static bool address_space_clone_cow_internal(struct mm_struct *source,
                                             struct mm_struct *destination,
                                             bool *allocation_exhausted, uint64_t *failure_free_pages)
{
    if (allocation_exhausted) *allocation_exhausted = false;
    if (!source || !destination || !source->pgd) {

        return false;
    }
    if (!address_space_create_internal(destination, allocation_exhausted, failure_free_pages)) {

        return false;
    }
    for (uint32_t pi = 0; pi < 256; ++pi) {
        uint64_t pml4e = source->pgd[pi];
        uint64_t *src_pdpt;
        if (!(pml4e & RELIEFNT_PAGE_PRESENT) ||
            !(pml4e & RELIEFNT_PAGE_TABLE_OWNED)) continue;
        src_pdpt = table_from_entry(pml4e);
        if (!src_pdpt) {  goto fail; }
        for (uint32_t di = 0; di < 512; ++di) {
            uint64_t pdpte = src_pdpt[di];
            uint64_t *src_pd;
            uint64_t region_start = ((uint64_t)pi << 39) | ((uint64_t)di << 30);
            if (!(pdpte & RELIEFNT_PAGE_PRESENT) || (pdpte & PAGE_SIZE_FLAG) ||
                !(pdpte & RELIEFNT_PAGE_TABLE_OWNED)) continue;
            src_pd = table_from_entry(pdpte);
            if (!src_pd) {  goto fail; }
            for (uint32_t ti = 0; ti < 512; ++ti) {
                uint64_t pde = src_pd[ti];
                uint64_t region_2m = region_start + (uint64_t)ti * PAGE_SIZE_2M;
                uint64_t *src_pt;
                if (!(pde & RELIEFNT_PAGE_PRESENT) || (pde & PAGE_SIZE_FLAG) ||
                    !(pde & RELIEFNT_PAGE_TABLE_OWNED)) continue;
                src_pt = table_from_entry(pde);
                if (!src_pt) {  goto fail; }
                bool have_user_leaf = false;
                for (uint32_t si = 0; si < 512; ++si) {
                    uint64_t leaf = src_pt[si];
                    if ((leaf & RELIEFNT_PAGE_USER) &&
                        ((leaf & RELIEFNT_PAGE_BACKED) ||
                         (!(leaf & RELIEFNT_PAGE_PRESENT) && (leaf & RELIEFNT_PAGE_SWAP)))) {
                        have_user_leaf = true;
                        break;
                    }
                }
                if (!have_user_leaf) continue;
                if (!prepare_user_range_with_stage_hint(destination, region_2m,
                                                       region_2m + PAGE_SIZE_2M,
                                                       allocation_exhausted, failure_free_pages)) {

                    goto fail;
                }
                uint64_t *dst_pdpt = table_from_entry(destination->pgd[pi]);
                uint64_t *dst_pd = dst_pdpt ? table_from_entry(dst_pdpt[di]) : NULL;
                uint64_t *dst_leaf_table = dst_pd ? table_from_entry(dst_pd[ti]) : NULL;
                if (!dst_leaf_table) {  goto fail; }
                for (uint32_t si = 0; si < 512; ++si) {
                    uint64_t leaf = src_pt[si];
                    uint64_t flags;
                    uint64_t phys;
                    if ((leaf & RELIEFNT_PAGE_USER) && !(leaf & RELIEFNT_PAGE_PRESENT) &&
                        (leaf & RELIEFNT_PAGE_SWAP)) {
                        uint64_t page = region_2m + (uint64_t)si * PAGE_SIZE;
                        int rc = mm_swap_clone_leaf ? mm_swap_clone_leaf(source, destination, page) : -1;
                        if (rc < 0) {
                            if (rc == -ENOMEM)
                                fork_cow_note_allocation_failure(allocation_exhausted, failure_free_pages);

                            goto fail;
                        }
                        dst_leaf_table[si] = leaf;
                        continue;
                    }
                    if (!(leaf & RELIEFNT_PAGE_BACKED) ||
                        !(leaf & RELIEFNT_PAGE_USER)) continue;
                    phys = leaf & RELIEFNT_PHYS_ADDR_MASK;
                    flags = leaf & ~(RELIEFNT_PHYS_ADDR_MASK | RELIEFNT_PAGE_USER |
                                     RELIEFNT_PAGE_PRESENT);
                    bool copied = !(leaf & (RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_SHARED)) &&
                                  paging_has_writable_alias(phys);
                    if(copied) {
                        uint64_t fresh=mm_alloc_accounted_page(NULL, MEMCG_ANON);
                        if(!fresh) {
                            fork_cow_note_allocation_failure(allocation_exhausted, failure_free_pages);
                             goto fail;
                        }
                        if(!mm_phys_to_virt(fresh) || !mm_phys_to_virt(phys)) {

                            mm_free_page(fresh);goto fail;
                        }
                        copy_page(fresh,phys);phys=fresh;
                    } else if (!(leaf & (RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_SHARED)) &&
                        ((leaf & RELIEFNT_PAGE_WRITABLE) ||
                         (leaf & RELIEFNT_PAGE_COW))) {
                        flags &= ~RELIEFNT_PAGE_WRITABLE;
                        flags |= RELIEFNT_PAGE_COW;
                    }
                    if (!copied && !(leaf & RELIEFNT_PAGE_DEVICE) &&
                        page_cache_retain(phys) != 0) mm_retain_page(phys);
                    dst_leaf_table[si] = phys | RELIEFNT_PAGE_USER | flags |
                        (leaf & RELIEFNT_PAGE_PRESENT);
                    ++destination->user_page_count;
                }
            }
        }
    }
    if (mm_shared_clone) {
        int rc = mm_shared_clone(source, destination);
        if (rc < 0) {
            if (rc == -ENOMEM)
                fork_cow_note_allocation_failure(allocation_exhausted, failure_free_pages);
             goto fail;
        }
    }
    /* Protect the parent only after every child allocation/reference succeeded. */
    for (uint32_t pi = 0; pi < 256; ++pi) {
        uint64_t pml4e = source->pgd[pi];
        uint64_t *pdpt = table_from_entry(pml4e);
        if (!pdpt || !(pml4e & RELIEFNT_PAGE_TABLE_OWNED)) continue;
        for (uint32_t di = 0; di < 512; ++di) {
            uint64_t *pd = table_from_entry(pdpt[di]);
            if (!pd || !(pdpt[di] & RELIEFNT_PAGE_TABLE_OWNED) ||
                (pdpt[di] & PAGE_SIZE_FLAG)) continue;
            for (uint32_t ti = 0; ti < 512; ++ti) {
                uint64_t *pt = table_from_entry(pd[ti]);
                if (!pt || !(pd[ti] & RELIEFNT_PAGE_TABLE_OWNED) ||
                    (pd[ti] & PAGE_SIZE_FLAG)) continue;
                for (uint32_t si = 0; si < 512; ++si) {
                    uint64_t *leaf = &pt[si];
                    if (!(*leaf & RELIEFNT_PAGE_PRESENT) && (*leaf & RELIEFNT_PAGE_SWAP))
                        continue;
                    if (!(*leaf & RELIEFNT_PAGE_BACKED) ||
                        !(*leaf & RELIEFNT_PAGE_USER) ||
                        (*leaf & (RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_SHARED))) continue;
                    if (paging_has_writable_alias(*leaf & RELIEFNT_PHYS_ADDR_MASK)) continue;
                    if ((*leaf & RELIEFNT_PAGE_WRITABLE) || (*leaf & RELIEFNT_PAGE_COW))
                        *leaf = (*leaf & ~RELIEFNT_PAGE_WRITABLE) | RELIEFNT_PAGE_COW;
                }
            }
        }
    }
    paging_note_mm_change();
    smp_flush_user_tlb();
    return true;
fail:
    address_space_destroy(destination);
    return false;
}

bool address_space_clone_cow(struct mm_struct *source, struct mm_struct *destination)
{ return address_space_clone_cow_internal(source, destination, NULL, NULL); }

bool address_space_clone_cow_fork(struct mm_struct *source, struct mm_struct *destination,
                                  bool *allocation_exhausted, uint64_t *failure_free_pages)
{ return address_space_clone_cow_internal(source, destination, allocation_exhausted, failure_free_pages); }

/** @brief Count real user table branches, aliased pages and swap leaves for fork.
 * @param source Writer-pinned parent root. @param pages Required physical pages
 * for its child tables, copied writable aliases, and peak range staging.
 * @param swapped Receives the number of child swap records to allocate.
 * @return True for a representable valid snapshot; no allocation or ownership
 * is retained. The caller must repeat after a wait or any MM change.
 */
bool address_space_fork_page_cost(const struct mm_struct *source,
                                  uint32_t *pages, uint64_t *swapped)
{
    if (!source || !source->pgd || !pages || !swapped) return false;
    uint64_t need = 1, slots = 0;
    for (uint32_t pi = 0; pi < 256; ++pi) {
        uint64_t pml4e = source->pgd[pi];
        if (!(pml4e & RELIEFNT_PAGE_PRESENT) || !(pml4e & RELIEFNT_PAGE_TABLE_OWNED)) continue;
        uint64_t *pdpt = table_from_entry(pml4e);
        if (!pdpt) return false;
        bool have_pdpt = false;
        for (uint32_t di = 0; di < 512; ++di) {
            uint64_t pdpte = pdpt[di];
            if (!(pdpte & RELIEFNT_PAGE_PRESENT) || (pdpte & PAGE_SIZE_FLAG) ||
                !(pdpte & RELIEFNT_PAGE_TABLE_OWNED)) continue;
            uint64_t *pd = table_from_entry(pdpte);
            if (!pd) return false;
            bool have_pd = false;
            for (uint32_t ti = 0; ti < 512; ++ti) {
                uint64_t pde = pd[ti];
                if (!(pde & RELIEFNT_PAGE_PRESENT) || (pde & PAGE_SIZE_FLAG) ||
                    !(pde & RELIEFNT_PAGE_TABLE_OWNED)) continue;
                uint64_t *pt = table_from_entry(pde);
                if (!pt) return false;
                bool have_pt = false;
                for (uint32_t si = 0; si < 512; ++si) {
                    uint64_t leaf = pt[si];
                    if (!(leaf & RELIEFNT_PAGE_USER)) continue;
                    if (!(leaf & RELIEFNT_PAGE_PRESENT) && (leaf & RELIEFNT_PAGE_SWAP)) {
                        ++slots; have_pt = true;
                    } else if (leaf & RELIEFNT_PAGE_BACKED) {
                        have_pt = true;
                        if (!(leaf & (RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_SHARED)) &&
                            paging_has_writable_alias(leaf & RELIEFNT_PHYS_ADDR_MASK)) ++need;
                    }
                }
                if (have_pt) { ++need; have_pd = true; }
            }
            if (have_pd) { ++need; have_pdpt = true; }
        }
        if (have_pdpt) ++need;
    }
    /* One staging root and two copied intermediate branches at peak. */
    need += 3;
    if (need > UINT32_MAX) return false;
    *pages = (uint32_t)need; *swapped = slots;
    return true;
}

/** @brief Destroy an owned user page-table branch and release mapped user pages.
 * @param entry Owned branch entry to release.
 * @param table_level Level of the table named by entry, from 1 through 3.
 */
static void destroy_user_branch(uint64_t entry, uint32_t table_level)
{
    uint64_t *table;
    if (!(entry & RELIEFNT_PAGE_PRESENT) ||
        !(entry & RELIEFNT_PAGE_TABLE_OWNED)) return;
    table = table_from_entry(entry);
    if (!table) return;
    for (uint32_t i = 0; i < 512; ++i) {
        uint64_t child = table[i];
        if (table_level < 3) {
            if ((child & RELIEFNT_PAGE_PRESENT) && !(child & PAGE_SIZE_FLAG))
                destroy_user_branch(child, table_level + 1);
        } else if ((child & RELIEFNT_PAGE_BACKED) &&
                   ((child & RELIEFNT_PAGE_PRESENT) || !(child & RELIEFNT_PAGE_SWAP)) &&
                   (child & RELIEFNT_PAGE_USER)) {
            uint64_t phys = child & RELIEFNT_PHYS_ADDR_MASK;
            if (child & RELIEFNT_PAGE_DEVICE) continue;
            note_dirty_leaf(child);
            if (page_cache_owns(phys)) page_cache_release(phys);
            else mm_free_page(phys);
        }
    }
    mm_free_page(entry & RELIEFNT_PHYS_ADDR_MASK);
}

/** @brief Release all private user tables and leaf ownership, then clear as.
 * @param as Address space to destroy; NULL is ignored.
 */
void address_space_destroy(struct mm_struct *as)
{
    if (!as) return;
    if (as->pgd) {
        if (mm_context_destroy) mm_context_destroy(as);
        for (uint32_t i = 0; i < 256; ++i)
            destroy_user_branch(as->pgd[i], 1);
        mm_free_page(as->cr3);
    }
    for (size_t i = 0; i < sizeof(*as); ++i) ((uint8_t *)as)[i] = 0;
}

/** @brief Prepare a user range with all private table pages committed atomically.
 * @param as Address space protected by the caller's execution ownership.
 * @param start Inclusive first byte of the range.
 * @param end Exclusive end, no greater than the canonical low-half boundary.
 * @param allocation_exhausted Optional ordinary-allocation hint.
 * @param failure_free_pages Optional total-free snapshot at that failure.
 * @return True when all 4 KiB leaf tables are privately writable; false leaves
 *         existing mappings untouched and frees every staged table page.
 */
static bool prepare_user_range_with_stage_hint(struct mm_struct *as, uint64_t start,
                                                uint64_t end, bool *allocation_exhausted,
                                                uint64_t *failure_free_pages)
{
    uint64_t first_region;
    uint64_t end_region;
    uint64_t stage_phys;
    uint64_t *stage_root;
    uint64_t old_root[512];
    bool needs_change = false;
    if (!as || !as->pgd || start < RELIEFNT_USER_BASE || start >= end ||
        end > RELIEFNT_USER_TOP ||
        (start < RELIEFNT_KERNEL_HOLE_END && end > RELIEFNT_KERNEL_HOLE_START)) {

        return false;
    }
    first_region = align_down(start, PAGE_SIZE_2M);
    end_region = align_down(end - 1, PAGE_SIZE_2M) + PAGE_SIZE_2M;
    if (end_region - first_region == PAGE_SIZE_2M) {
        enum user_region_preparation result = prepare_empty_user_region(
            as->pgd, first_region, allocation_exhausted, failure_free_pages);
        if (result != USER_REGION_NEEDS_STAGING) return result == USER_REGION_READY;
    }
    for (uint64_t region = first_region; region < end_region; region += PAGE_SIZE_2M) {
        if (!user_region_prepared(as->pgd, region)) {
            needs_change = true;
            break;
        }
    }
    if (!needs_change) return true;
    stage_phys = alloc_table();
    if (!stage_phys) {
        fork_cow_note_allocation_failure(allocation_exhausted, failure_free_pages);
         return false;
    }
    stage_root = (uint64_t *)mm_phys_to_virt(stage_phys);
    if (!stage_root) {

        mm_free_page(stage_phys);
        return false;
    }
    for (uint32_t i = 0; i < 512; ++i) {
        stage_root[i] = as->pgd[i];
        old_root[i] = as->pgd[i];
    }
    for (uint64_t region = first_region; region < end_region; region += PAGE_SIZE_2M) {
        uint32_t pml4_index = (uint32_t)((region >> 39) & 511u);
        uint32_t pdpt_index = (uint32_t)((region >> 30) & 511u);
        uint32_t pd_index = (uint32_t)((region >> 21) & 511u);
        uint64_t *pdpt;
        uint64_t *pd;
        if (user_region_prepared(stage_root, region)) continue;
        pdpt = ensure_staged_child(stage_root, 0, pml4_index, allocation_exhausted, failure_free_pages);
        if (!pdpt) {  goto rollback; }
        pd = ensure_staged_child(pdpt, 1, pdpt_index, allocation_exhausted, failure_free_pages);
        if (!pd) {  goto rollback; }
        if (!ensure_staged_child(pd, 2, pd_index, allocation_exhausted, failure_free_pages)) {
             goto rollback;
        }
    }
    for (uint32_t i = 0; i < 512; ++i) as->pgd[i] = stage_root[i];
    publish_staged_children(as->pgd, 0);
    mm_free_page(stage_phys);
    paging_note_mm_change();
    smp_flush_user_tlb();
    for (uint32_t i = 0; i < 256; ++i)
        release_replaced_tables(old_root[i], as->pgd[i], 1);
    return true;
rollback:
    for (uint32_t i = 0; i < 256; ++i)
        discard_staged_branch(stage_root[i], 1);
    mm_free_page(stage_phys);
    return false;
}

bool address_space_prepare_user_range(struct mm_struct *as, uint64_t start, uint64_t end)
{ return prepare_user_range_with_stage_hint(as, start, end, NULL, NULL); }

/** @brief Install one owned user leaf with caller-validated protection flags.
 * @param as Address space receiving the mapping.
 * @param vaddr User byte address; page-aligned internally.
 * @param phys Aligned physical backing page.
 * @param flags Mapping protection and ownership flags; writable/executable
 *              combinations are permitted after the VMA policy checks.
 * @return True when an empty leaf is installed; false leaves caller ownership.
 * Empty leaves need no cross-CPU invalidation; any prior removal and any
 * staged parent replacement must already have completed their invalidation.
 */
bool address_space_map_user_page(struct mm_struct *as, uint64_t vaddr,
                                 uint64_t phys, uint64_t flags)
{
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte;
    if (!as || !phys || (phys & ~RELIEFNT_PHYS_ADDR_MASK) ||
        (phys & (PAGE_SIZE - 1)) || !user_address_valid(page) ||
        !nx_enabled) return false;
    if (!address_space_prepare_user_range(as, page, page + PAGE_SIZE)) return false;
    pte = address_space_pte(as, page);
    if (!pte || (*pte & RELIEFNT_PAGE_BACKED) ||
        paging_user_entry_kind(as, page) == PAGING_USER_ENTRY_SWAP) return false;
    *pte = phys | RELIEFNT_PAGE_USER | flags |
           ((flags & RELIEFNT_PAGE_PROTNONE) ? 0 : RELIEFNT_PAGE_PRESENT);
    ++as->user_page_count;
    if ((flags & RELIEFNT_PAGE_DEVICE) && mm_context_device_changed)
        mm_context_device_changed(as);
    x86_64_invlpg(page);
    return true;
}

/** @brief Publish one slot-backed nonpresent user leaf.
 * @param as Live execution-owned root. @param vaddr User byte address.
 * @param flags Validated protection bits. @return True when an empty leaf is
 * installed; caller retains responsibility for its separately prepared slot.
 */
bool address_space_map_user_swap(struct mm_struct *as, uint64_t vaddr,
                                 uint64_t flags)
{
    const uint64_t allowed = RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC |
        RELIEFNT_PAGE_PROTNONE | RELIEFNT_PAGE_COW | RELIEFNT_PAGE_PWT |
        RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_PAT;
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    if (!as || !user_address_valid(page) || (flags & ~allowed)) return false;
    if (!address_space_prepare_user_range(as, page, page + PAGE_SIZE)) return false;
    uint64_t *pte = address_space_pte(as, page);
    if (!pte || (*pte & RELIEFNT_PAGE_BACKED) ||
        paging_user_entry_kind(as, page) == PAGING_USER_ENTRY_SWAP) return false;
    *pte = RELIEFNT_PAGE_USER | RELIEFNT_PAGE_SWAP | flags;
    x86_64_invlpg(page);
    paging_note_mm_change();
    return true;
}

/** @brief Write-protect a resident user leaf for one synchronous swap write.
 * @param as Execution-owned root. @param vaddr User byte address.
 * @return Original PTE, or zero when not an eligible backed user leaf.
 */
uint64_t paging_user_swap_freeze(struct mm_struct *as, uint64_t vaddr)
{
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte = address_space_pte(as, page);
    if (!pte) return 0;
    uint64_t old = __atomic_load_n(pte, __ATOMIC_SEQ_CST);
    if (!(old & RELIEFNT_PAGE_USER) || !(old & RELIEFNT_PAGE_BACKED) ||
        (!(old & RELIEFNT_PAGE_PRESENT) && (old & RELIEFNT_PAGE_SWAP)) ||
        (old & (RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_SHARED))) return 0;
    old = __atomic_fetch_and(pte, ~RELIEFNT_PAGE_WRITABLE, __ATOMIC_SEQ_CST);
    paging_note_mm_change();
    smp_flush_user_tlb();
    return old;
}

/** @brief Restore a frozen leaf after a failed or cancelled slot write.
 * @param as Execution-owned root. @param vaddr User byte address.
 * @param original Snapshot returned by paging_user_swap_freeze.
 * @return True when the same physical leaf was restored.
 */
bool paging_user_swap_restore(struct mm_struct *as, uint64_t vaddr, uint64_t original)
{
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte = address_space_pte(as, page);
    if (!pte || !original) return false;
    uint64_t current = __atomic_load_n(pte, __ATOMIC_SEQ_CST);
    if (!(current & RELIEFNT_PAGE_BACKED) ||
        (!(current & RELIEFNT_PAGE_PRESENT) && (current & RELIEFNT_PAGE_SWAP)) ||
        (current & RELIEFNT_PHYS_ADDR_MASK) != (original & RELIEFNT_PHYS_ADDR_MASK))
        return false;
    __atomic_store_n(pte, original | (current & 0x60ULL), __ATOMIC_SEQ_CST);
    paging_note_mm_change();
    smp_flush_user_tlb();
    return true;
}

/** @brief Publish a slot marker in place of the same frozen physical frame.
 * @param as Execution-owned root. @param vaddr User byte address.
 * @param original PTE before freezing. @return True after TLB synchronization.
 */
bool paging_user_swap_commit(struct mm_struct *as, uint64_t vaddr, uint64_t original)
{
    const uint64_t allowed = RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC |
        RELIEFNT_PAGE_PROTNONE | RELIEFNT_PAGE_COW | RELIEFNT_PAGE_PWT |
        RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_PAT;
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte = address_space_pte(as, page);
    if (!pte || !original) return false;
    uint64_t current = __atomic_load_n(pte, __ATOMIC_SEQ_CST);
    if (!(current & RELIEFNT_PAGE_BACKED) || (current & RELIEFNT_PAGE_WRITABLE) ||
        (!(current & RELIEFNT_PAGE_PRESENT) && (current & RELIEFNT_PAGE_SWAP)) ||
        (current & RELIEFNT_PHYS_ADDR_MASK) != (original & RELIEFNT_PHYS_ADDR_MASK))
        return false;
    __atomic_store_n(pte, RELIEFNT_PAGE_USER | RELIEFNT_PAGE_SWAP | (original & allowed),
                     __ATOMIC_SEQ_CST);
    if (as->user_page_count) --as->user_page_count;
    paging_note_mm_change();
    smp_flush_user_tlb();
    return true;
}

/** @brief Publish one successfully read RAM frame over a swap marker.
 * @param as Execution-owned root. @param vaddr User byte address.
 * @param phys Owned aligned RAM frame. @param writable Resolve COW for a write.
 * @return True on transfer, false when the slot or physical address is invalid.
 */
bool paging_user_swap_in(struct mm_struct *as, uint64_t vaddr, uint64_t phys,
                         bool writable)
{
    const uint64_t allowed = RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC |
        RELIEFNT_PAGE_COW | RELIEFNT_PAGE_PWT | RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_PAT;
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte = address_space_pte(as, page);
    if (!pte || !phys || (phys & ~RELIEFNT_PHYS_ADDR_MASK) ||
        (phys & (PAGE_SIZE - 1)) || !nx_enabled) return false;
    uint64_t old = __atomic_load_n(pte, __ATOMIC_SEQ_CST);
    if (!(old & RELIEFNT_PAGE_USER) || (old & RELIEFNT_PAGE_PRESENT) ||
        !(old & RELIEFNT_PAGE_SWAP) || (old & RELIEFNT_PAGE_PROTNONE)) return false;
    uint64_t flags = old & allowed;
    if (writable && (flags & RELIEFNT_PAGE_COW))
        flags = (flags & ~RELIEFNT_PAGE_COW) | RELIEFNT_PAGE_WRITABLE;
    __atomic_store_n(pte, phys | RELIEFNT_PAGE_USER | RELIEFNT_PAGE_PRESENT | flags,
                     __ATOMIC_SEQ_CST);
    ++as->user_page_count;
    paging_note_mm_change();
    smp_flush_user_tlb();
    return true;
}

/** @brief Materialize a swap leaf without changing its access permissions.
 * @param as Execution-owned root. @param vaddr User byte address.
 * @param phys Owned aligned RAM frame. @return True after transferring ownership.
 */
bool paging_user_swap_materialize(struct mm_struct *as, uint64_t vaddr,
                                  uint64_t phys)
{
    const uint64_t allowed = RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC |
        RELIEFNT_PAGE_PROTNONE | RELIEFNT_PAGE_COW | RELIEFNT_PAGE_PWT |
        RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_PAT;
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte = address_space_pte(as, page);
    if (!pte || !phys || (phys & ~RELIEFNT_PHYS_ADDR_MASK) ||
        (phys & (PAGE_SIZE - 1)) || !nx_enabled) return false;
    uint64_t old = __atomic_load_n(pte, __ATOMIC_SEQ_CST);
    if (!(old & RELIEFNT_PAGE_USER) || (old & RELIEFNT_PAGE_PRESENT) ||
        !(old & RELIEFNT_PAGE_SWAP)) return false;
    uint64_t flags = old & allowed;
    if (!(flags & RELIEFNT_PAGE_PROTNONE)) flags |= RELIEFNT_PAGE_PRESENT;
    __atomic_store_n(pte, phys | RELIEFNT_PAGE_USER | flags, __ATOMIC_SEQ_CST);
    ++as->user_page_count;
    paging_note_mm_change();
    smp_flush_user_tlb();
    return true;
}

/** @brief Change permissions while retaining the current mapping's ownership.
 * @param as Address space with the mapped leaf.
 * @param vaddr Address within the leaf page.
 * @param flags New protection and software permission bits, validated against
 *              the VMA limits; NX is controlled independently of write access.
 * @return True after an existing backed mapping changes; false on invalid input.
 */
bool address_space_protect_user_page(struct mm_struct *as, uint64_t vaddr,
                                     uint64_t flags)
{
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte;
    uint64_t entry;
    if (!as || !user_address_valid(page))
        return false;
    pte = address_space_pte(as, page);
    if (!pte) return false;
    entry = __atomic_load_n(pte, __ATOMIC_SEQ_CST);
    bool swapped = !(entry & RELIEFNT_PAGE_PRESENT) && (entry & RELIEFNT_PAGE_SWAP);
    if (!(entry & RELIEFNT_PAGE_USER) || (!swapped && !(entry & RELIEFNT_PAGE_BACKED)))
        return false;
    if ((flags & RELIEFNT_PAGE_WRITABLE) && !(entry & RELIEFNT_PAGE_WRITABLE) &&
        !(entry & (RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_SHARED)))
        flags = (flags & ~RELIEFNT_PAGE_WRITABLE) | RELIEFNT_PAGE_COW;
    uint64_t replacement, observed;
    do {
        observed = entry;
        uint64_t preserved = entry & (RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_SHARED |
            RELIEFNT_PAGE_PWT | RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_PAT | 0x60ULL);
        replacement = swapped ? RELIEFNT_PAGE_USER | RELIEFNT_PAGE_SWAP | flags |
            (preserved & (RELIEFNT_PAGE_PWT | RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_PAT)) :
            (entry & RELIEFNT_PHYS_ADDR_MASK) | RELIEFNT_PAGE_USER | flags | preserved |
            ((flags & RELIEFNT_PAGE_PROTNONE) ? 0 : RELIEFNT_PAGE_PRESENT);
    } while (!__atomic_compare_exchange_n(pte, &entry, replacement, false,
                                           __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    entry = observed;
    if (!swapped) note_dirty_leaf(entry);
    if (((entry ^ *pte) & RELIEFNT_PAGE_DEVICE) && mm_context_device_changed)
        mm_context_device_changed(as);
    x86_64_invlpg(page);
    paging_note_mm_change();
    return true;
}

/** @brief Remove a user leaf without releasing its backing reference.
 * @param as Address space containing the leaf.
 * @param vaddr Address within the leaf page.
 * @return Physical backing page to the caller, or zero when absent.
 */
uint64_t address_space_unmap_user_page(struct mm_struct *as, uint64_t vaddr)
{
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte;
    uint64_t entry;
    if (!as || !user_address_valid(page)) return 0;
    pte = address_space_pte(as, page);
    if (!pte) return 0;
    entry = *pte;
    if ((entry & RELIEFNT_PAGE_USER) && !(entry & RELIEFNT_PAGE_PRESENT) &&
        (entry & RELIEFNT_PAGE_SWAP)) {
        if (!mm_swap_record_remove) return 0;
        *pte = 0;
        x86_64_invlpg(page);
        paging_note_mm_change();
        mm_swap_record_remove(as, page);
        return 0;
    }
    if (!(entry & RELIEFNT_PAGE_BACKED)) return 0;
    entry = __atomic_exchange_n(pte, 0, __ATOMIC_SEQ_CST);
    note_dirty_leaf(entry);
    if (as->user_page_count) --as->user_page_count;
    if ((entry & RELIEFNT_PAGE_DEVICE) && mm_context_device_changed)
        mm_context_device_changed(as);
    x86_64_invlpg(page);
    paging_note_mm_change();
    return entry & RELIEFNT_PHYS_ADDR_MASK;
}

/** @brief Return the physical backing page for a mapped user address.
 * @param as Address space to inspect.
 * @param vaddr Address within the mapping.
 * @return Aligned physical page, or zero when no backing exists.
 */
uint64_t address_space_user_page_phys(const struct mm_struct *as, uint64_t vaddr)
{
    uint64_t *pte = address_space_pte(as, vaddr);
    return pte && ((*pte & RELIEFNT_PAGE_PRESENT) || !(*pte & RELIEFNT_PAGE_SWAP)) &&
           (*pte & RELIEFNT_PAGE_BACKED) ?
           (*pte & RELIEFNT_PHYS_ADDR_MASK) : 0;
}

/** @brief Return the user leaf's hardware/software flags without its PFN.
 * @param as Address space to inspect.
 * @param vaddr Address within the queried page.
 * @return Leaf flags, or zero if unmapped or outside the user range.
 */
uint64_t address_space_user_page_flags(const struct mm_struct *as, uint64_t vaddr)
{
    uint64_t *pte = address_space_pte(as, vaddr);
    return pte ? (*pte & ~RELIEFNT_PHYS_ADDR_MASK) : 0;
}

/** @brief Test whether a user leaf is present and readable.
 * @param as Address space to inspect.
 * @param vaddr Address within the queried page.
 * @return True for a present user PTE.
 */
bool address_space_user_page_readable(const struct mm_struct *as, uint64_t vaddr)
{
    uint64_t *pte = address_space_pte(as, vaddr);
    return pte && ((*pte & (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER)) ==
                   (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER));
}

static bool address_space_user_write_branches(const struct mm_struct *as, uint64_t vaddr);

/** @brief Retry a fault after another thread installed adequate page permissions.
 * @param as Address space sharing the mapping.
 * @param vaddr Fault address.
 * @param fault_error x86 page-fault error flags.
 * @return True after invalidating a now-usable stale translation. A queued
 * COW write fault can retain PRESENT after a sibling made the leaf writable;
 * retry it only when all current user branches also authorize the write.
 */
bool address_space_retry_mapped_user_page(const struct mm_struct *as,
                                          uint64_t vaddr, uint64_t fault_error)
{
    uint64_t *pte;
    uint64_t entry;
    if (!as || (fault_error & ~0x17ULL) || !user_address_valid(vaddr))
        return false;
    if ((fault_error & 1ULL) &&
        ((fault_error & ~4ULL) != 3ULL ||
         !address_space_user_write_branches(as, vaddr))) return false;
    pte = address_space_pte(as, vaddr);
    if (!pte) return false;
    entry = *pte;
    if ((entry & (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER)) !=
        (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER)) return false;
    if ((fault_error & 2ULL) && !(entry & RELIEFNT_PAGE_WRITABLE)) return false;
    if ((fault_error & 16ULL) && (entry & RELIEFNT_PAGE_NOEXEC)) return false;
    x86_64_invlpg(align_down(vaddr, PAGE_SIZE));
    if (!(fault_error & 1ULL)) paging_note_mm_change();
    return true;
}

/** @brief Test whether a present user mapping logically allows writes without resolving COW.
 * @param as Address space, or NULL for an invalid mapping.
 * @param vaddr Address within the queried page.
 * @return True for a present user-writable leaf, including a shared cache
 * first-write notification leaf; the latter remains hardware read-only.
 */
bool address_space_user_page_writable(const struct mm_struct *as, uint64_t vaddr)
{
    uint64_t *pte = address_space_pte(as, vaddr);
    uint64_t required = RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER;
    return pte && ((*pte & required) == required) &&
           (*pte & (RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_WRITE_NOTIFY));
}

/** @brief Check effective write permission on all user page-table branches.
 * @param as Address space pinned by the caller's execution ownership, nullable.
 * @param vaddr Low canonical user byte address.
 * @return True only when all three present user branch entries allow writes;
 * large, absent and supervisor branches are rejected. No leaf is modified,
 * no frame is retained and no allocator, provider or sleeping path is entered.
 */
static bool address_space_user_write_branches(const struct mm_struct *as, uint64_t vaddr)
{
    if (!as || !as->pgd || !user_address_valid(vaddr)) return false;
    const uint64_t required=RELIEFNT_PAGE_PRESENT|RELIEFNT_PAGE_USER|RELIEFNT_PAGE_WRITABLE;
    uint64_t entry=__atomic_load_n(&as->pgd[(vaddr>>39)&511u],__ATOMIC_SEQ_CST);
    if ((entry&required)!=required || (entry&PAGE_SIZE_FLAG)) return false;
    uint64_t *table=table_from_entry(entry); if (!table) return false;
    entry=__atomic_load_n(&table[(vaddr>>30)&511u],__ATOMIC_SEQ_CST);
    if ((entry&required)!=required || (entry&PAGE_SIZE_FLAG)) return false;
    table=table_from_entry(entry); if (!table) return false;
    entry=__atomic_load_n(&table[(vaddr>>21)&511u],__ATOMIC_SEQ_CST);
    return (entry&required)==required && !(entry&PAGE_SIZE_FLAG);
}

/** @brief Test ordinary resident user RAM without resolving any page fault.
 * @param as Execution-pinned address space. @param vaddr User byte address.
 * @param writing True when kernel copyout needs hardware write permission.
 * @return True only for a present accessible RAM leaf, with every branch
 * writable on copyout. COW and first-write notification destinations are
 * rejected before taking a data lock. No allocation, TLB update or reference
 * transfer; the caller keeps MM/page ownership stable throughout the copy.
 */
bool address_space_user_page_copyable(const struct mm_struct *as, uint64_t vaddr, bool writing)
{
    if (writing && !address_space_user_write_branches(as, vaddr)) return false;
    uint64_t flags = address_space_user_page_flags(as, vaddr);
    uint64_t required = RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER |
                        (writing ? RELIEFNT_PAGE_WRITABLE : 0);
    uint64_t excluded = RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_PROTNONE |
                       (writing ? RELIEFNT_PAGE_COW | RELIEFNT_PAGE_WRITE_NOTIFY : 0);
    return (flags & required) == required && !(flags & excluded);
}

/** @brief Resolve an authorized shared-cache write or retry a stale translation.
 * @param as Address space whose VMA and PTE lifetime the caller stabilizes with
 * the execution writer; NULL is rejected. @param vaddr Faulting user address.
 * @return True after notifying dirty before publishing a tracked writable leaf,
 * or after locally invalidating an already-writable cache leaf; false on an
 * ineligible branch, leaf or frame. Caller has validated a current writable
 * shared-file VMA and ordinary present/write fault. The PTE owns the frame;
 * cache lookup/notification takes the IRQ-safe cache lock, without allocation,
 * provider I/O, sleeping or reference transfer. Concurrent hardware A/D-bit
 * changes are tolerated by the atomic PTE update.
 */
bool address_space_shared_write_fault(struct mm_struct *as, uint64_t vaddr)
{
    uint64_t page=align_down(vaddr,PAGE_SIZE), *pte=address_space_pte(as,page);
    if (!pte || !page_cache_note_write || !address_space_user_write_branches(as,page)) return false;
    uint64_t entry=__atomic_load_n(pte,__ATOMIC_SEQ_CST);
    const uint64_t required=RELIEFNT_PAGE_PRESENT|RELIEFNT_PAGE_USER|
                            RELIEFNT_PAGE_SHARED;
    const uint64_t excluded=RELIEFNT_PAGE_DEVICE|RELIEFNT_PAGE_COW|RELIEFNT_PAGE_PROTNONE;
    if ((entry&required)!=required || (entry&excluded) ||
        !page_cache_owns(entry&RELIEFNT_PHYS_ADDR_MASK)) return false;
    uint64_t write_bits=entry&(RELIEFNT_PAGE_WRITABLE|RELIEFNT_PAGE_WRITE_NOTIFY);
    if (write_bits==RELIEFNT_PAGE_WRITABLE) {
        /* Another CPU committed the first write. Its PTE is already writable;
         * invalidate this CPU's stale restrictive translation before retry. */
        x86_64_invlpg(page); paging_note_mm_change(); return true;
    }
    if (write_bits!=RELIEFNT_PAGE_WRITE_NOTIFY) return false;
    /* The frame remains pinned by the PTE under the execution writer. This
     * commits known-dirty under cache_lock before any CPU sees writable PTE. */
    page_cache_note_write(entry&RELIEFNT_PHYS_ADDR_MASK);
#ifdef RELIEFNT_DIRTY_PROBE
    /** @brief Test-only observation immediately before PTE publication.
     * @param as Borrowed execution-owned address space. @param page User page.
     * The fixture must not alter the PTE or transfer a frame reference.
     */
    extern void paging_test_before_shared_write_publish(struct mm_struct *as, uint64_t page);
    paging_test_before_shared_write_publish(as,page);
#endif
    do {
        if ((entry&(required|RELIEFNT_PAGE_WRITE_NOTIFY))!=(required|RELIEFNT_PAGE_WRITE_NOTIFY) ||
            (entry&(excluded|RELIEFNT_PAGE_WRITABLE))) return false;
    } while (!__atomic_compare_exchange_n(pte,&entry,
                 (entry|RELIEFNT_PAGE_WRITABLE)&~RELIEFNT_PAGE_WRITE_NOTIFY,false,
                 __ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST));
    x86_64_invlpg(page); paging_note_mm_change(); return true;
}

/** @brief Rearm dirty tracking on a selected shared file PTE.
 * @param as Address space stabilized by the execution writer.
 * @param vaddr Page-aligned user address whose cache page is already dirty.
 * @return True if changed. The caller must complete a TLB shootdown before I/O.
 */
bool address_space_rearm_shared_write(struct mm_struct *as, uint64_t vaddr)
{
    uint64_t *pte = address_space_pte(as, vaddr);
    if (!pte) return false;
    const uint64_t required = RELIEFNT_PAGE_USER | RELIEFNT_PAGE_SHARED;
    uint64_t entry = __atomic_load_n(pte, __ATOMIC_SEQ_CST);
    uint64_t replacement;
    do {
        if ((entry & required) != required || (entry & RELIEFNT_PAGE_DEVICE) ||
            !(entry & (RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_DIRTY)))
            return false;
        replacement = entry & ~(RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_DIRTY);
        if (entry & RELIEFNT_PAGE_WRITABLE) replacement |= RELIEFNT_PAGE_WRITE_NOTIFY;
    } while (!__atomic_compare_exchange_n(pte, &entry, replacement,
                                           false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    return true;
}

/** @brief Test whether a user leaf is a borrowed device PFN mapping.
 * @param as Address space to inspect.
 * @param vaddr Address within the mapping.
 * @return True for a backed leaf marked as device memory.
 */
bool address_space_user_page_is_device(const struct mm_struct *as, uint64_t vaddr)
{
    uint64_t *pte = address_space_pte(as, vaddr);
    return pte && (*pte & RELIEFNT_PAGE_BACKED) &&
           (*pte & RELIEFNT_PAGE_DEVICE);
}

/** @brief Count mapped user bytes in KiB, including inaccessible backed leaves.
 * @param as Address space to inspect.
 * @return Per-address-space mapped byte count divided by 1024.
 */
uint64_t address_space_user_memory_kib(const struct mm_struct *as)
{
    return as ? as->user_page_count * (PAGE_SIZE / 1024ULL) : 0;
}

/** @brief Count resident owned user RAM pages, excluding borrowed device PFNs.
 * @param as Address space to inspect.
 * @return Resident user bytes in KiB.
 */
uint64_t address_space_user_resident_kib(const struct mm_struct *as)
{
    uint64_t pages = 0;
    if (!as || !as->pgd) return 0;
    for (uint32_t pi = 0; pi < 256; ++pi) {
        uint64_t *pdpt = table_from_entry(as->pgd[pi]);
        if (!pdpt || !(as->pgd[pi] & RELIEFNT_PAGE_TABLE_OWNED)) continue;
        for (uint32_t di = 0; di < 512; ++di) {
            uint64_t *pd = table_from_entry(pdpt[di]);
            if (!pd || !(pdpt[di] & RELIEFNT_PAGE_TABLE_OWNED) ||
                (pdpt[di] & PAGE_SIZE_FLAG)) continue;
            for (uint32_t ti = 0; ti < 512; ++ti) {
                uint64_t *pt = table_from_entry(pd[ti]);
                if (!pt || !(pd[ti] & RELIEFNT_PAGE_TABLE_OWNED) ||
                    (pd[ti] & PAGE_SIZE_FLAG)) continue;
                for (uint32_t si = 0; si < 512; ++si) {
                    uint64_t leaf = pt[si];
                    if ((leaf & RELIEFNT_PAGE_BACKED) &&
                        (leaf & RELIEFNT_PAGE_USER) &&
                        ((leaf & RELIEFNT_PAGE_PRESENT) || !(leaf & RELIEFNT_PAGE_SWAP)) &&
                        !(leaf & RELIEFNT_PAGE_DEVICE)) ++pages;
                }
            }
        }
    }
    return pages * (PAGE_SIZE / 1024ULL);
}

/** @brief Map the initial stack pages ending at stack_top, rolling back failures.
 * @param as Address space receiving the stack.
 * @param stack_top Exclusive stack end, at or below USER_TOP.
 * @return True when all initial pages are mapped.
 */
bool address_space_map_user_stack(struct mm_struct *as, uint64_t stack_top)
{
    uint64_t first;
    uint32_t mapped = 0;
    if (!as || stack_top <= (uint64_t)RELIEFNT_USER_STACK_PAGES * PAGE_SIZE ||
        stack_top > RELIEFNT_USER_TOP || (stack_top & (PAGE_SIZE - 1))) return false;
    first = stack_top - (uint64_t)RELIEFNT_USER_STACK_PAGES * PAGE_SIZE;
    if (first < RELIEFNT_USER_BASE ||
        (first < RELIEFNT_KERNEL_HOLE_END && stack_top > RELIEFNT_KERNEL_HOLE_START))
        return false;
    for (uint32_t i = 0; i < RELIEFNT_USER_STACK_PAGES; ++i) {
        uint64_t page = first + (uint64_t)i * PAGE_SIZE;
        uint64_t phys = mm_alloc_accounted_page(NULL, MEMCG_ANON);
        if (!phys || !address_space_map_user_page(as, page, phys,
                RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC)) {
            if (phys) mm_free_page(phys);
            while (mapped) {
                uint64_t old = address_space_unmap_user_page(
                    as, first + (uint64_t)(--mapped) * PAGE_SIZE);
                if (old) mm_free_page(old);
            }
            return false;
        }
        ++mapped;
    }
    return true;
}

/** @brief Allocate and map one user stack-growth page.
 * @param as Address space receiving the page.
 * @param page Aligned virtual page address.
 * @return True for an existing or newly mapped stack page.
 */
bool address_space_map_user_stack_page(struct mm_struct *as, uint64_t page)
{
    uint64_t phys;
    if (!as || (page & (PAGE_SIZE - 1)) || !user_address_valid(page)) return false;
    if (address_space_user_page_phys(as, page)) return true;
    phys = mm_alloc_accounted_page(NULL, MEMCG_ANON);
    if (!phys) return false;
    if (!address_space_map_user_page(as, page, phys,
                                     RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC)) {
        mm_free_page(phys);
        return false;
    }
    return true;
}

/** @brief Resolve a private COW write by retaining lazy-free backing or copying.
 * @param as Address space containing the faulting leaf.
 * @param vaddr Faulting virtual byte address.
 * @return True after restoring write permission. A sibling with a stale
 * read-only translation to unchanged backing can safely retry its write.
 * Replaced backing stays retained through synchronous TLB invalidation.
 */
bool address_space_handle_cow_fault(struct mm_struct *as, uint64_t vaddr)
{
    uint64_t page = align_down(vaddr, PAGE_SIZE);
    uint64_t *pte;
    uint64_t entry;
    uint64_t old_phys;
    uint64_t new_phys;
    if (!as || !user_address_valid(page)) return false;
    pte = address_space_pte(as, page);
    if (!pte) return false;
    entry = *pte;
    if (!(entry & RELIEFNT_PAGE_PRESENT) || !(entry & RELIEFNT_PAGE_COW))
        return false;
    old_phys = entry & RELIEFNT_PHYS_ADDR_MASK;
    if (mm_page_cancel_lazy_free && mm_page_cancel_lazy_free(old_phys)) {
        uint64_t replacement;
        do {
            replacement = (entry & ~RELIEFNT_PAGE_COW) | RELIEFNT_PAGE_WRITABLE;
        } while (!__atomic_compare_exchange_n(pte, &entry, replacement, false,
                                               __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
        /* R/W is only relaxed; a peer can still read the same frame. If its
         * old read-only entry faults on a write, retry it after local INVLPG. */
        x86_64_invlpg(page);
        return true;
    }
    new_phys = mm_alloc_accounted_page(NULL, MEMCG_ANON);
    if (!new_phys) return false;
    copy_page(new_phys, old_phys);
    *pte = new_phys | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER |
           RELIEFNT_PAGE_WRITABLE |
           (entry & (RELIEFNT_PAGE_NOEXEC | RELIEFNT_PAGE_PWT |
                     RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_PAT));
    /* CLONE_VM siblings can still read the old leaf without entering the
     * kernel. Retire their cached translations before releasing the frame,
     * otherwise they can miss private writes or read a recycled page. */
    smp_flush_tlb_for_root(as->cr3);
    if (page_cache_owns(old_phys)) page_cache_release(old_phys);
    else mm_free_page(old_phys);
    return true;
}

/** @brief Find or construct a supervisor leaf in the inherited high-half PDPT under mmio_lock.
 * @param address Validated aligned reserved high-half virtual page (module/device).
 * @param create True to allocate missing PD/PT pages from the physical allocator.
 * @return Borrowed leaf or NULL; failed creation rolls back its new branch.
 */
static uint64_t *kernel_shared_leaf(uint64_t address,bool create)
{
    uint64_t *pdpte=&kernel_shared_pdpt[(address>>30)&511u];
    bool new_pd=false;
    if(!(*pdpte&RELIEFNT_PAGE_PRESENT)) {
        if(!create) return NULL;
        uint64_t physical=mm_alloc_page();
        if(!physical) return NULL;
        uint64_t *table=mm_phys_to_virt(physical);
        if(!table) { mm_free_page(physical); return NULL; }
        zero_table(table);
        *pdpte=physical|RELIEFNT_PAGE_PRESENT|RELIEFNT_PAGE_WRITABLE|RELIEFNT_PAGE_TABLE_OWNED;
        new_pd=true;
    }
    if(*pdpte&(PAGE_SIZE_FLAG|RELIEFNT_PAGE_USER)) return NULL;
    uint64_t *pd=mm_phys_to_virt(*pdpte&RELIEFNT_PHYS_ADDR_MASK);
    if(!pd) return NULL;
    uint64_t *pde=&pd[(address>>21)&511u];
    if(!(*pde&RELIEFNT_PAGE_PRESENT)) {
        if(!create) return NULL;
        uint64_t physical=mm_alloc_page();
        uint64_t *table=physical ? mm_phys_to_virt(physical) : NULL;
        if(!table) {
            if(physical) mm_free_page(physical);
            if(new_pd) {
                uint64_t old=*pdpte&RELIEFNT_PHYS_ADDR_MASK;
                *pdpte=0; smp_flush_user_tlb(); mm_free_page(old);
            }
            return NULL;
        }
        zero_table(table);
        *pde=physical|RELIEFNT_PAGE_PRESENT|RELIEFNT_PAGE_WRITABLE|RELIEFNT_PAGE_TABLE_OWNED;
    }
    if(*pde&(PAGE_SIZE_FLAG|RELIEFNT_PAGE_USER)) return NULL;
    uint64_t *pt=mm_phys_to_virt(*pde&RELIEFNT_PHYS_ADDR_MASK);
    return pt ? &pt[(address>>12)&511u] : NULL;
}
/** @brief Test whether a dynamically owned shared table has any remaining entries.
 * @param table Stable 512-entry page-table page under mmio_lock.
 * @return True when entirely empty, allowing reclamation after TLB synchronization.
 */
static bool kernel_shared_table_empty(const uint64_t *table)
{
    for(uint32_t i=0;i<512;++i) if(table[i]) return false;
    return true;
}

/** @brief Validate one complete reserved supervisor-only device virtual page.
 * @param address Candidate virtual device page.
 * @return True for an aligned address in the device-only high-half window.
 */
static bool io_page_address(uint64_t address)
{
    return address >= RELIEFNT_IOREMAP_BASE && address < RELIEFNT_IOREMAP_END &&
        !(address & (PAGE_SIZE - 1));
}

/** @brief Install a high device page UC/RW/NX without constructing a RAM alias.
 * @param address Valid aligned reserved device virtual page, currently absent.
 * @param physical Aligned representable physical BAR page with no RAM alias.
 * @return True or false; short map lock spans table allocation. The caller owns
 * the range and synchronizes all CPU TLBs before publication; no device RAM owner.
 */
bool paging_io_map_page(uint64_t address, uint64_t physical)
{
    if (mm_phys_is_ram(physical, PAGE_SIZE)) return false;
    return paging_io_map_device_page(address,physical,RELIEFNT_PAGE_PCD|RELIEFNT_PAGE_PWT);
}

/** @brief Install one supervisor RW/NX DEVICE alias with an admitted policy.
 * @param address Reserved aligned virtual page. @param physical Retained PFN.
 * @param cache_bits Exact 4 KiB PWT/PCD/PAT flags. @return True after mapping.
 * Caller retains physical backing, serializes policy and flushes TLBs before use.
 */
bool paging_io_map_device_page(uint64_t address,uint64_t physical,uint64_t cache_bits)
{
    const uint64_t cache_mask=RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD|RELIEFNT_PAGE_PAT;
    if (!nx_enabled || !io_page_address(address) || (physical & (PAGE_SIZE - 1)) ||
        !physical || !paging_phys_addressable(physical, PAGE_SIZE) ||
        (cache_bits & ~cache_mask)) return false;
    raw_spin_lock(&mmio_lock);
    if (paging_kernel_direct_map_range(physical, PAGE_SIZE) &&
        !permanent_io_alias(physical, cache_bits)) {
        raw_spin_unlock(&mmio_lock);
        return false;
    }
    uint64_t *pte = kernel_shared_leaf(address, true);
    if (!pte || *pte) { raw_spin_unlock(&mmio_lock); return false; }
    *pte = physical | RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE |
        RELIEFNT_PAGE_NOEXEC | cache_bits;
    raw_spin_unlock(&mmio_lock);
    return true;
}

/** @brief Retire a complete stopped BAR with one CPU-wide TLB synchronization.
 * @param address Aligned reserved virtual base, all mapping users retired.
 * @param bytes Nonzero page-aligned extent entirely within the device window.
 * @return True if removed, false if invalid/partly absent, without mutation on
 * rejection. Empty owned tables are detached before the single shootdown and
 * freed only after it; physical device pages are never freed or dereferenced.
 */
static bool unmap_kernel_range(uint64_t address, uint64_t bytes)
{
    raw_spin_lock(&mmio_lock);
    for (uint64_t offset = 0; offset < bytes; offset += PAGE_SIZE) {
        uint64_t *pte = kernel_shared_leaf(address + offset, false);
        if (!pte || !(*pte & RELIEFNT_PAGE_PRESENT)) {
            raw_spin_unlock(&mmio_lock); return false;
        }
    }
    for (uint64_t offset = 0; offset < bytes; offset += PAGE_SIZE)
        *kernel_shared_leaf(address + offset, false) = 0;
    uint64_t retired = 0;
    for (uint64_t at = address; at < address + bytes;) {
        uint64_t *pdpte = &kernel_shared_pdpt[(at >> 30) & 511u];
        if (*pdpte & RELIEFNT_PAGE_PRESENT) {
            uint64_t pd_phys = *pdpte & RELIEFNT_PHYS_ADDR_MASK;
            uint64_t *pd = mm_phys_to_virt(pd_phys);
            uint64_t *pde = &pd[(at >> 21) & 511u];
            if ((*pde & (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED)) ==
                (RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_TABLE_OWNED)) {
                uint64_t pt_phys = *pde & RELIEFNT_PHYS_ADDR_MASK;
                uint64_t *pt = mm_phys_to_virt(pt_phys);
                if (kernel_shared_table_empty(pt)) {
                    *pde = 0;
                    /* Retired tables form an allocation-free physical list.
                     * Aligned next-page values have PRESENT=0, so speculative
                     * old walks cannot interpret list links as valid entries. */
                    pt[0] = retired; retired = pt_phys;
                }
            }
            if ((*pdpte & RELIEFNT_PAGE_TABLE_OWNED) && kernel_shared_table_empty(pd)) {
                *pdpte = 0;
                pd[0] = retired; retired = pd_phys;
            }
        }
        at = (at & ~(PAGE_SIZE_2M - 1)) + PAGE_SIZE_2M;
    }
    smp_flush_user_tlb();
    while (retired) {
        uint64_t *table = mm_phys_to_virt(retired);
        uint64_t next = table[0];
        mm_free_page(retired); retired = next;
    }
    raw_spin_unlock(&mmio_lock);
    return true;
}

bool paging_io_unmap_range(uint64_t address, uint64_t bytes)
{
    if (!io_page_address(address) || !bytes || (bytes & (PAGE_SIZE - 1)) ||
        bytes > RELIEFNT_IOREMAP_END - address) return false;
    return unmap_kernel_range(address, bytes);
}

_Static_assert(VMALLOC_END < RELIEFNT_IOREMAP_BASE &&
               (VMALLOC_START >> 39) == (RELIEFNT_IOREMAP_BASE >> 39),
               "vmalloc must stay inside the shared kernel branch");

/** @brief Install RAM aliases in the supervisor NX window. Caller owns the reserved VA. */
int vmap_pages_range_noflush(unsigned long addr, unsigned long end, pgprot_t prot,
                             struct page **pages, unsigned int page_shift)
{
    if (!nx_enabled || page_shift != PAGE_SHIFT || !pages || addr < VMALLOC_START ||
        end <= addr || end - 1 > VMALLOC_END || ((addr | end) & ~PAGE_MASK) ||
        (prot != PAGE_KERNEL && prot != PAGE_KERNEL_RO))
        return -EINVAL;
    unsigned long cursor = addr;
    int ret = 0;
    for (; cursor < end; cursor += PAGE_SIZE, ++pages) {
        struct page *page = *pages;
        if (!page || !page->head || !page->phys || (page->phys & ~PAGE_MASK) ||
            !paging_kernel_direct_map_range(page->phys, PAGE_SIZE)) {
            ret = -EINVAL;
            break;
        }
        raw_spin_lock(&mmio_lock);
        uint64_t *pte = kernel_shared_leaf(cursor, true);
        if (!pte) ret = -ENOMEM;
        else if (*pte) ret = -EBUSY;
        else *pte = page->phys | prot;
        raw_spin_unlock(&mmio_lock);
        if (ret) break;
    }
    if (ret && cursor != addr) (void)unmap_kernel_range(addr, cursor - addr);
    return ret;
}

void vunmap_range(unsigned long addr, unsigned long end)
{
    if (addr < VMALLOC_START || end <= addr || end - 1 > VMALLOC_END ||
        ((addr | end) & ~PAGE_MASK)) return;
    (void)unmap_kernel_range(addr, end - addr);
}

#ifdef CONFIG_MODULES
/* The module window lives in the already-shared high-half PDPT, so adding a
 * module never requires patching existing process PML4s. Physical aliases
 * share the normal identity/direct-map leaves and are protected together. */
#include <reliefnt/module_memory.h>
_Static_assert(((RELIEFNT_MODULE_BASE>>39)&511u)==KERNEL_SHARED_PML4_INDEX,
               "module mappings must use the shared module/device branch");
_Static_assert(RELIEFNT_MODULE_BASE>=RELIEFNT_KERNEL_DIRECT_MAP_BASE+RELIEFNT_KERNEL_DIRECT_MAP_SIZE,
               "module window overlaps physical direct map");
_Static_assert(((RELIEFNT_MODULE_END-1)>>39)==(RELIEFNT_MODULE_BASE>>39),
               "module window crosses the inherited branch");

/** @brief Test an aligned virtual page against the reserved module window.
 * @param address Candidate virtual page.
 * @return True for an aligned complete page in the window; no locks.
 */
static bool module_page_address(uint64_t address)
{
    return address>=RELIEFNT_MODULE_BASE && address<RELIEFNT_MODULE_END &&
           !(address&(PAGE_SIZE-1));
}
/** @brief Map one privately owned physical page RW/NX and remove executable aliases.
 * @param address Aligned virtual module page, not already mapped.
 * @param physical Allocator-owned RAM page within the supervisor direct map.
 * @param original_alias Required output retaining original alias flags for release.
 * @return True on success; does not take ownership of physical RAM. Task context.
 */
bool paging_module_map_page(uint64_t address,uint64_t physical,uint64_t *original_alias)
{
    if(!nx_enabled || !module_page_address(address) || !physical ||
       (physical&(PAGE_SIZE-1)) || physical < 0x100000ULL ||
       (physical >= RELIEFNT_KERNEL_HOLE_START && physical < RELIEFNT_KERNEL_HOLE_END) ||
       !paging_kernel_direct_map_range(physical,PAGE_SIZE) ||
       !original_alias) return false;
    raw_spin_lock(&mmio_lock);
    for(uint32_t i=0;i<mmio_run_count;++i) if(physical>=mmio_runs[i].start && physical<mmio_runs[i].end) {
        raw_spin_unlock(&mmio_lock); return false;
    }
    uint64_t *alias=mmio_leaf(physical);
    if(!alias || !(*alias&RELIEFNT_PAGE_PRESENT) ||
       (*alias&(RELIEFNT_PAGE_USER|RELIEFNT_PAGE_PCD|RELIEFNT_PAGE_PWT))) {
        raw_spin_unlock(&mmio_lock); return false;
    }
    uint64_t *pte=kernel_shared_leaf(address,true);
    if(!pte || *pte) { raw_spin_unlock(&mmio_lock); return false; }
    *original_alias=*alias&~RELIEFNT_PHYS_ADDR_MASK;
    *alias|=RELIEFNT_PAGE_NOEXEC|RELIEFNT_PAGE_WRITABLE;
    *pte=physical|RELIEFNT_PAGE_PRESENT|RELIEFNT_PAGE_WRITABLE|RELIEFNT_PAGE_NOEXEC;
    smp_flush_user_tlb();
    raw_spin_unlock(&mmio_lock); return true;
}
/** @brief Query a stable module leaf under the shared map lock.
 * @param address Aligned module virtual page.
 * @param physical Optional output for backing page.
 * @param flags Optional output for complete non-address PTE bits.
 * @return True only for an existing present supervisor leaf; no ownership transfer.
 */
bool paging_module_page(uint64_t address,uint64_t *physical,uint64_t *flags)
{
    if(!module_page_address(address)) return false;
    raw_spin_lock(&mmio_lock);
    uint64_t *pte=kernel_shared_leaf(address,false);
    bool found=pte && (*pte&RELIEFNT_PAGE_PRESENT) && !(*pte&RELIEFNT_PAGE_USER);
    if(found) {
        if(physical) *physical=*pte&RELIEFNT_PHYS_ADDR_MASK;
        if(flags) *flags=*pte&~RELIEFNT_PHYS_ADDR_MASK;
    }
    raw_spin_unlock(&mmio_lock); return found;
}
/** @brief Seal module and physical aliases using a globally synchronized RO/NX intermediate state.
 * @param address Mapped module virtual page whose execution is excluded by caller.
 * @param flags Final leaf permissions; only W and NX bits are accepted.
 * @return True on success, false without changes for invalid flags/missing mapping.
 * Task context; a CPU cannot retain writable aliases when RX becomes visible.
 */
bool paging_module_protect_page(uint64_t address,uint64_t flags)
{
    if(!module_page_address(address) || flags&~(RELIEFNT_PAGE_WRITABLE|RELIEFNT_PAGE_NOEXEC) ||
       ((flags&RELIEFNT_PAGE_WRITABLE) && !(flags&RELIEFNT_PAGE_NOEXEC))) return false;
    raw_spin_lock(&mmio_lock);
    uint64_t *pte=kernel_shared_leaf(address,false);
    uint64_t physical=pte ? *pte&RELIEFNT_PHYS_ADDR_MASK : 0;
    uint64_t *alias=physical ? mmio_existing_leaf(physical) : NULL;
    if(!pte || !(*pte&RELIEFNT_PAGE_PRESENT) || !alias) {
        raw_spin_unlock(&mmio_lock); return false;
    }
    *alias=(*alias|RELIEFNT_PAGE_NOEXEC)&~RELIEFNT_PAGE_WRITABLE;
    *pte=physical|RELIEFNT_PAGE_PRESENT|RELIEFNT_PAGE_NOEXEC;
    smp_flush_user_tlb();
    if(flags!=RELIEFNT_PAGE_NOEXEC) {
        if(flags&RELIEFNT_PAGE_WRITABLE) *alias|=RELIEFNT_PAGE_WRITABLE;
        *pte=physical|RELIEFNT_PAGE_PRESENT|flags;
        smp_flush_user_tlb();
    }
    raw_spin_unlock(&mmio_lock); return true;
}
/** @brief Unmap quiescent module RAM before restoring aliases and reclaiming empty tables.
 * @param address Aligned module virtual page with no admitted users/execution.
 * @param original_alias Non-address flags saved by successful map.
 * @return Removed physical page, still caller-owned, or zero for absent input.
 */
uint64_t paging_module_unmap_page(uint64_t address,uint64_t original_alias)
{
    if(!module_page_address(address)) return 0;
    raw_spin_lock(&mmio_lock);
    uint64_t *pte=kernel_shared_leaf(address,false);
    if(!pte || !(*pte&RELIEFNT_PAGE_PRESENT)) {
        raw_spin_unlock(&mmio_lock); return 0;
    }
    uint64_t physical=*pte&RELIEFNT_PHYS_ADDR_MASK;
    uint64_t *alias=mmio_existing_leaf(physical);
    uint64_t *pdpte=&kernel_shared_pdpt[(address>>30)&511u];
    uint64_t pd_phys=*pdpte&RELIEFNT_PHYS_ADDR_MASK;
    uint64_t *pd=mm_phys_to_virt(pd_phys);
    uint64_t *pde=&pd[(address>>21)&511u];
    uint64_t pt_phys=*pde&RELIEFNT_PHYS_ADDR_MASK;
    uint64_t *pt=mm_phys_to_virt(pt_phys);
    *pte=0;
    bool free_pt=kernel_shared_table_empty(pt),free_pd=false;
    if(free_pt) { *pde=0; free_pd=kernel_shared_table_empty(pd); if(free_pd) *pdpte=0; }
    smp_flush_user_tlb(); /* Retire executable translations before restoring writable aliases. */
    if(alias) *alias=physical|(original_alias&~RELIEFNT_PHYS_ADDR_MASK);
    smp_flush_user_tlb();
    if(free_pt) mm_free_page(pt_phys);
    if(free_pd) mm_free_page(pd_phys);
    raw_spin_unlock(&mmio_lock); return physical;
}
#endif

EXPORT_SYMBOL(paging_kernel_direct_map);

EXPORT_SYMBOL(paging_kernel_direct_map_range);
EXPORT_SYMBOL(paging_kernel_direct_map_next);
EXPORT_SYMBOL(paging_mmio_writecombined);
