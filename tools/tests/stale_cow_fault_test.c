/* SPDX-License-Identifier: Apache-2.0 */
#define main paging_fixture_main
#include "paging_protection_test.c"
#undef main

static uint64_t lazy_free_frame;

/** @brief Cancel the fixture's advice for its exclusively owned frame. */
bool mm_page_cancel_lazy_free(uint64_t phys)
{
    if (phys != lazy_free_frame) return false;
    lazy_free_frame = 0;
    return true;
}

/** @brief A stale read-only translation can keep reading and retry writes locally. */
static void test_lazy_free_write_retry(void)
{
    struct address_space as = {0};
    const uint64_t va = RELIEFNT_USER_BASE;
    assert(address_space_create(&as));
    uint64_t phys = mm_alloc_page();
    assert(address_space_map_user_page(&as, va, phys,
                                       RELIEFNT_PAGE_COW | RELIEFNT_PAGE_NOEXEC));
    lazy_free_frame = phys;
    sibling_cached_phys = phys;
    unsigned shootdowns = user_tlb_shootdowns;
    unsigned allocations = allocation_attempts;
    uint64_t sequence = paging_mm_change_seq();
    assert(!address_space_retry_mapped_user_page(&as, va, 7));
    assert(address_space_handle_cow_fault(&as, va));
    assert(!lazy_free_frame && address_space_user_page_phys(&as, va) == phys);
    assert(allocation_attempts == allocations);
    assert(sibling_cached_phys == phys && user_tlb_shootdowns == shootdowns);
    assert(address_space_retry_mapped_user_page(&as, va, 7));
    assert(paging_mm_change_seq() == sequence);
    assert(!address_space_retry_mapped_user_page(&as, va, 0x15));
    sibling_cached_phys = 0;
    address_space_destroy(&as);
}

int main(void)
{
    assert(paging_fixture_main() == 0);
    test_lazy_free_write_retry();
    struct address_space parent = {0}, child = {0};
    const uint64_t va = RELIEFNT_USER_BASE;
    assert(address_space_create(&parent));
    uint64_t physical = mm_alloc_page();
    assert(address_space_map_user_page(&parent, va, physical,
                                       RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC));
    assert(address_space_clone_cow(&parent, &child));
    assert(!address_space_retry_mapped_user_page(&parent, va, 7));
    /* Both siblings faulted on a read-only COW leaf. The first handler has
     * already published a private writable leaf when the second runs. */
    assert(address_space_handle_cow_fault(&parent, va));
    assert(!address_space_handle_cow_fault(&parent, va));
    assert(address_space_retry_mapped_user_page(&parent, va, 7));
    assert(!address_space_retry_mapped_user_page(&child, va, 7));
    assert(!address_space_retry_mapped_user_page(&parent, va, 15));
    assert(!address_space_retry_mapped_user_page(&parent, va, 0x15));
    assert(!address_space_retry_mapped_user_page(&parent, va, 0x27));
    uint64_t branch = parent.pml4[(va >> 39) & 511u];
    parent.pml4[(va >> 39) & 511u] &= ~RELIEFNT_PAGE_WRITABLE;
    assert(!address_space_retry_mapped_user_page(&parent, va, 7));
    parent.pml4[(va >> 39) & 511u] = branch;
    assert(address_space_protect_user_page(&parent, va, RELIEFNT_PAGE_NOEXEC));
    assert(!address_space_retry_mapped_user_page(&parent, va, 7));
    assert(address_space_protect_user_page(&parent, va,
                                           RELIEFNT_PAGE_NOEXEC | RELIEFNT_PAGE_PROTNONE));
    assert(!address_space_retry_mapped_user_page(&parent, va, 7));
    address_space_destroy(&parent);
    address_space_destroy(&child);
    for (unsigned i = 0; i < 1024; ++i) assert(!pages[i].refs);
    puts("PASS stale COW fault retry preserves read-only, NX and PROT_NONE protection");
    return 0;
}
