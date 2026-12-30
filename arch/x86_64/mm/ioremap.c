/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include "internal.h"
#include <linux/io.h>
#include <reliefnt/export.h>
#include <reliefnt/paging.h>
#include <reliefnt/pat.h>
#include <reliefnt/heap.h>
#include <reliefnt/lock.h>
#include <reliefnt/module_memory.h>
#include <reliefnt/smp.h>
#include <reliefnt/mm.h>

_Static_assert((RELIEFNT_IOREMAP_BASE >> 39) == (RELIEFNT_MODULE_BASE >> 39),
               "device and module maps must inherit their shared PDPT");
_Static_assert(((RELIEFNT_IOREMAP_END - 1) >> 39) == (RELIEFNT_IOREMAP_BASE >> 39),
               "device maps cannot cross the inherited branch");
_Static_assert(RELIEFNT_IOREMAP_BASE >= RELIEFNT_MODULE_END &&
               RELIEFNT_IOREMAP_BASE >= RELIEFNT_KERNEL_DIRECT_MAP_BASE + RELIEFNT_KERNEL_DIRECT_MAP_SIZE,
               "device maps must not overlap RAM or module windows");

struct io_mapping {
    struct io_mapping *next;
    uint64_t address, bytes;
    struct paging_cache_claim cache;
};
static struct io_mapping *mappings;
static DEFINE_RAW_SPINLOCK(mapping_lock);

/** @brief Claim a distinct supervisor mapping with the requested cache policy.
 * @param physical Page-aligned physical base.
 * @param bar Allow compatible permanent device aliases inside a PCI range.
 * @param bytes Nonzero page-aligned length; full physical extent must fit a PTE.
 * @param cache_bits Admitted PWT/PCD/PAT bits for every mapped leaf.
 * @return Owned supervisor pointer or NULL on invalid, incompatible or failed
 * construction. Task context after allocator setup; mapping_lock precedes the
 * MMIO policy lock, and neither spans hardware/provider I/O. The physical
 * policy is retained until unmap; rollback releases its tables and claim only.
 */
static void *paging_ioremap_owned(uint64_t physical, uint64_t bytes, uint64_t cache_bits, bool bar)
{
    if ((physical & 4095u) || !bytes || (bytes & 4095u) ||
        !physical || !paging_phys_addressable(physical, bytes) ||
        bytes > RELIEFNT_IOREMAP_END - RELIEFNT_IOREMAP_BASE) return NULL;
    struct io_mapping *mapping = kernel_malloc(sizeof(*mapping));
    if (!mapping) return NULL;
    *mapping = (struct io_mapping){0};
    raw_spin_lock(&mapping_lock);
    bool claimed = bar ? paging_cache_claim_bar(&mapping->cache, physical, bytes, cache_bits) :
                         paging_cache_claim_exact(&mapping->cache, physical, bytes, cache_bits);
    if (!claimed) {
        raw_spin_unlock(&mapping_lock);
        kernel_free(mapping);
        return NULL;
    }
    struct io_mapping **link = &mappings;
    uint64_t address = RELIEFNT_IOREMAP_BASE;
    while (*link) {
        if ((*link)->address - address >= bytes) break;
        address = (*link)->address + (*link)->bytes;
        link = &(*link)->next;
    }
    uint64_t mapped = 0;
    if (bytes <= RELIEFNT_IOREMAP_END - address) {
        while (mapped < bytes && paging_io_map_device_page(address + mapped, physical + mapped,cache_bits))
            mapped += 4096;
    }
    if (mapped != bytes) {
        if (mapped) (void)paging_io_unmap_range(address, mapped);
        paging_cache_claim_release(&mapping->cache);
        raw_spin_unlock(&mapping_lock);
        kernel_free(mapping);
        return NULL;
    }
    mapping->next = *link;
    mapping->address = address;
    mapping->bytes = bytes;
    smp_flush_user_tlb(); /* Publish the entire BAR in one shared-map transaction. */
    *link = mapping;
    raw_spin_unlock(&mapping_lock);
    return (void *)(uintptr_t)address;
}

/** @brief Map an unowned PCI BAR uncached, rejecting known RAM pages.
 * @param physical Page-aligned base. @param bytes Complete page-aligned extent.
 * @return Owned supervisor mapping or NULL on conflict/failure; the caller
 * retains device backing and the mapping owns its physical cache policy.
 */
void *paging_ioremap_uc(uint64_t physical,uint64_t bytes)
{
    if ((physical & 4095u) || !bytes || (bytes & 4095u) ||
        !physical || !paging_phys_addressable(physical,bytes))return NULL;
    /* BARs may not manufacture an uncoordinated alias of any known RAM. */
    for(uint64_t offset=0;offset<bytes;offset+=4096)
        if(mm_phys_is_ram(physical+offset,4096))return NULL;
    return paging_ioremap_owned(physical, bytes, RELIEFNT_PAGE_PWT | RELIEFNT_PAGE_PCD, true);
}

/** @brief Map one retained device page using the existing user cache policy.
 * @param physical Aligned page outside the direct map. @param cache_bits PTE policy.
 * @return Owned supervisor alias or NULL on conflict/failure; caller retires it
 * before backing release, after which its cache-policy claim is consumed.
 */
void *paging_ioremap_device_page(uint64_t physical,uint64_t cache_bits)
{
    const uint64_t mask=RELIEFNT_PAGE_PWT|RELIEFNT_PAGE_PCD|RELIEFNT_PAGE_PAT;
    if(cache_bits&~mask)return NULL;
    return paging_ioremap_owned(physical, 4096, cache_bits, false);
}

/** @brief Retire one exact high device mapping after hardware/users quiesce.
 * @param pointer Owned base returned by a high PCI or DEVICE mapping helper.
 * @param bytes Original complete mapped length, page aligned.
 * @return True if retired, false for wrong base/length/stale pointer. Task context;
 * all CPU translations retire before table/node and policy release. Physical
 * device or RAM backing is never freed by this operation.
 */
bool paging_iounmap(void *pointer, uint64_t bytes)
{
    raw_spin_lock(&mapping_lock);
    struct io_mapping **link = &mappings;
    while (*link && (*link)->address != (uintptr_t)pointer) link = &(*link)->next;
    struct io_mapping *mapping = *link;
    if (!mapping || mapping->bytes != bytes) {
        raw_spin_unlock(&mapping_lock);
        return false;
    }
    if (!paging_io_unmap_range(mapping->address, bytes)) {
        raw_spin_unlock(&mapping_lock);
        return false;
    }
    *link = mapping->next;
    paging_cache_claim_release(&mapping->cache);
    raw_spin_unlock(&mapping_lock);
    kernel_free(mapping);
    return true;
}

/* The direct map has exactly one virtual address per physical byte. Two
 * callers mapping different lengths at the same offset cannot be told apart
 * by iounmap(). Retain the longer UC extent until the final user leaves.
 * Execution ownership serializes this list and the direct-map transitions. */
struct iomem_area {
    struct iomem_area *next;
    void __iomem *addr;
    phys_addr_t phys;
    unsigned long length;
    unsigned int users;
    bool direct, wc;
};
static struct iomem_area *iomem_areas;

static void __iomem *ioremap_prot_range(resource_size_t phys, unsigned long size, bool wc)
{
    unsigned long offset = phys & 4095UL;
    phys_addr_t start = phys - offset;
    if (!size || size > UINT64_MAX - offset - 4095UL)
        return NULL;
    unsigned long length = (size + offset + 4095UL) & ~4095UL;
    if (start > UINT64_MAX - length || !paging_phys_addressable(start, length))
        return NULL;

    uint64_t flags;
    void *addr = NULL;
    kernel_execution_lock_irqsave(&flags);
    bool direct = !wc && paging_kernel_direct_map_range(start, length);
    struct iomem_area *area;
    for (area = iomem_areas; area; area = area->next) {
        if (area->phys != phys || area->direct != direct || area->wc != wc)
            continue;
        if (!direct && length != area->length)
            continue;
        if (area->users == UINT32_MAX)
            goto out;
        if (length > area->length) {
            if (!paging_acquire_mmio(start, length))
                goto out;
            paging_release_mmio(start, area->length);
            area->length = length;
        }
        ++area->users;
        addr = area->addr;
        goto out;
    }

    area = kernel_malloc(sizeof(*area));
    if (!area)
        goto out;
    if (direct) {
        if (paging_acquire_mmio(start, length))
            addr = paging_kernel_direct_map(start);
    } else if (wc) {
        bool device = true;
        for (unsigned long i = 0; i < length; i += 4096) {
            if (mm_phys_is_ram(start + i, 4096)) {
                device = false;
                break;
            }
        }
        if (device) addr = paging_ioremap_owned(start, length, RELIEFNT_PAGE_PAT, true);
    } else {
        addr = paging_ioremap_uc(start, length);
    }
    if (!addr) {
        kernel_free(area);
        goto out;
    }
    addr = (u8 *)addr + offset;
    *area = (struct iomem_area){ .next = iomem_areas, .addr = addr, .phys = phys,
                                  .length = length, .users = 1, .direct = direct, .wc = wc };
    iomem_areas = area;
out:
    kernel_execution_unlock_irqrestore(flags);
    return addr;
}

void __iomem *ioremap(resource_size_t phys, unsigned long size)
{
    return ioremap_prot_range(phys, size, false);
}
EXPORT_SYMBOL(ioremap);

/** @brief Prefer WC for graphics apertures and retain UC when the firmware
 * alias or the platform PAT configuration requires it. */
void __iomem *ioremap_wc(resource_size_t phys, unsigned long size)
{
    void __iomem *addr = NULL;
    if (arch_pat_writecombine_ready()) addr = ioremap_prot_range(phys, size, true);
    return addr ? addr : ioremap(phys, size);
}
EXPORT_SYMBOL(ioremap_wc);

void __iomem *ioremap_uc(resource_size_t phys, unsigned long size)
{
    return ioremap(phys, size);
}
EXPORT_SYMBOL(ioremap_uc);

void iounmap(volatile void __iomem *addr)
{
    if (!addr)
        return;
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    struct iomem_area **link = &iomem_areas;
    while (*link && (*link)->addr != addr)
        link = &(*link)->next;
    struct iomem_area *area = *link;
    if (area && !--area->users) {
        if (area->direct) {
            paging_release_mmio(area->phys & ~4095ULL, area->length);
        } else if (!paging_iounmap((void *)((uintptr_t)addr & ~4095UL), area->length)) {
            /* Keep ownership if the page-table teardown failed. */
            ++area->users;
            goto out;
        }
        *link = area->next;
        kernel_free(area);
    }
out:
    kernel_execution_unlock_irqrestore(flags);
}
EXPORT_SYMBOL(iounmap);
