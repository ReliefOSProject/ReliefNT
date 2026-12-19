/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <reliefnt/paging.h>
#undef RELIEFNT_KERNEL_DIRECT_MAP_BASE
#define RELIEFNT_KERNEL_DIRECT_MAP_BASE 0
#ifndef USERCOPY_IMPL
#define USERCOPY_IMPL "../../kernel/exec/usercopy_task.c"
#endif
#include USERCOPY_IMPL

static unsigned char page[4096] __attribute__((aligned(4096)));
static unsigned char cow_page[4096] __attribute__((aligned(4096)));
static unsigned char *mapped_page = page;
static bool blocked;
static uint64_t page_flags;
static unsigned page_references = 1, cow_references = 1, cow_faults;
static struct paging_writable_alias *registered_alias;

/** @brief Translate one fixture physical address, optionally simulating a hole.
 * @param phys Physical byte address represented by its host pointer.
 * @return The borrowed host pointer or NULL when the map is unavailable.
 */
void *mm_phys_to_virt(uint64_t phys) { return blocked ? NULL : (void *)(uintptr_t)phys; }
/** @brief Return the fixture's single user page.
 * @param as Borrowed address space. @param va Fixture user address.
 * @return Host-backed fake physical page base.
 */
uint64_t address_space_user_page_phys(const struct address_space *as, uint64_t va)
{ (void)as; (void)va; return (uintptr_t)mapped_page; }
/** @brief Return the modeled COW/shared state of the single user mapping.
 * @param as Borrowed address space. @param va Fixture user address.
 * @return Configured leaf flags.
 */
uint64_t address_space_user_page_flags(const struct address_space *as, uint64_t va)
{ (void)as; (void)va; return page_flags; }
/** @brief Keep the fixture in ordinary RAM.
 * @param as Borrowed address space. @param va Fixture user address.
 * @return False.
 */
bool address_space_user_page_is_device(const struct address_space *as, uint64_t va)
{ (void)as; (void)va; return false; }
/** @brief Snapshot ownership of either modeled RAM frame.
 * @param physical Original or post-COW frame. @return Current references.
 */
uint32_t mm_page_refcount(uint64_t physical)
{ return physical == (uintptr_t)page ? page_references : cow_references; }
/** @brief Retain the exact frame selected by a production pin.
 * @param physical Original or post-COW frame.
 */
void mm_retain_page(uint64_t physical)
{
    assert(physical == (uintptr_t)page || physical == (uintptr_t)cow_page);
    if (physical == (uintptr_t)page)
        ++page_references;
    else
        ++cow_references;
}
/** @brief Release one pin while preserving the modeled mapping owner.
 * @param physical Original or post-COW frame.
 */
void mm_free_page(uint64_t physical)
{
    assert(physical == (uintptr_t)page || physical == (uintptr_t)cow_page);
    if (physical == (uintptr_t)page) {
        assert(page_references > 1);
        --page_references;
    } else {
        assert(cow_references > 1);
        --cow_references;
    }
}
/** @brief Register the existing external-reader fork contract.
 * @param alias Owner-embedded empty registry node. @param physical Retained frame.
 */
void paging_writable_alias_add(struct paging_writable_alias *alias, uint64_t physical)
{
    assert(!registered_alias && !alias->physical);
    alias->physical = physical;
    registered_alias = alias;
}
/** @brief Remove an optional external alias before the backing put.
 * @param alias Pin whose registry membership may be absent.
 */
void paging_writable_alias_remove(struct paging_writable_alias *alias)
{
    if (registered_alias == alias) registered_alias = NULL;
    alias->next = NULL;
    alias->physical = 0;
}
/** @brief Mark the fixture page readable.
 * @param as Borrowed address space. @param va Fixture user address.
 * @return True.
 */
bool address_space_user_page_readable(const struct address_space *as, uint64_t va)
{ (void)as; (void)va; return true; }
/** @brief Mark the fixture page writable.
 * @param as Borrowed address space. @param va Fixture user address.
 * @return True.
 */
bool address_space_user_page_writable(const struct address_space *as, uint64_t va)
{ (void)as; (void)va; return true; }
/** @brief Reject unnecessary COW faults.
 * @param as Borrowed address space. @param va Fixture user address.
 * @return False.
 */
bool address_space_handle_cow_fault(struct address_space *as, uint64_t va)
{ (void)as; (void)va; return false; }
/** @brief Resolve only the modeled private COW mapping.
 * @param task Borrowed task. @param va Fixture user address. @param error Fault flags.
 * @return One after COW replacement, zero for an unexpected fault.
 */
int syscall_handle_task_page_fault(struct task *task, uint64_t va, uint64_t error)
{
    (void)task; (void)va;
    if (error != 6 || !(page_flags & RELIEFNT_PAGE_COW)) return 0;
    ++cow_faults;
    mapped_page = cow_page;
    page_flags &= ~RELIEFNT_PAGE_COW;
    return 1;
}

/** @brief Check external-reader aliases and ordinary splice COW frame pins.
 * @param task Fixture task. @param address Page-aligned fixture user mapping.
 */
static void check_page_pins(struct task *task, uint64_t address)
{
    struct paging_writable_alias pin = {0};
    mapped_page = page;
    page_flags = RELIEFNT_PAGE_COW;
    assert(!user_pin_read_page(task, address, &pin));
    assert(pin.physical == (uintptr_t)cow_page && cow_faults == 1);
    assert(registered_alias == &pin && cow_references == 2);
    user_unpin_read_page(&pin);
    assert(!pin.physical && !registered_alias && cow_references == 1);

    mapped_page = page;
    page_flags = RELIEFNT_PAGE_SHARED;
    assert(!user_pin_read_page(task, address, &pin));
    assert(pin.physical == (uintptr_t)page && !registered_alias && page_references == 2);
    user_unpin_read_page(&pin);
    assert(!pin.physical && page_references == 1);

    page_flags = RELIEFNT_PAGE_COW;
    assert(!user_pin_read_page_cow(task, address, &pin));
    assert(pin.physical == (uintptr_t)page && mapped_page == page && cow_faults == 1);
    assert((page_flags & RELIEFNT_PAGE_COW) && !registered_alias && page_references == 2);
    user_unpin_read_page(&pin);
    assert(!pin.physical && page_references == 1);

    blocked = true;
    assert(user_pin_read_page_cow(task, address, &pin) == -LINUX_EFAULT);
    assert(!pin.physical && page_references == 1);
    blocked = false;
}

/** @brief Verify copies reject missing physical aliases and preserve data.
 * @return Zero after all fixture assertions succeed.
 */
int main(void)
{
    struct task task = {0};
    unsigned char source = 0x5a, result = 0;
    uint64_t va = RELIEFNT_USER_BASE + 4096;
    blocked = true;
    assert(user_copy_to_task(&task, va, &source, 1) == -LINUX_EFAULT && !page[0]);
    assert(user_copy_from_task(&task, &result, va, 1) == -LINUX_EFAULT && !result);
    blocked = false;
    assert(!user_copy_to_task(&task, va, &source, 1));
    assert(!user_copy_from_task(&task, &result, va, 1) && result == source);
    check_page_pins(&task, va);
    puts("PASS task copies, external-reader fork aliases and splice COW pins");
    return 0;
}
