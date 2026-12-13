/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../mm/user/cache.c"

static struct task owner;
static bool advised[3];
static uint64_t permissions[3];
static unsigned protections, flushes, marked_events, cancelled;
static unsigned fail_at;

bool address_space_user_entry_next(const struct address_space *as, uint64_t start,
                                   uint64_t end, uint64_t *page,
                                   uint64_t *phys, uint64_t *flags)
{
    assert(as == sched_task_as(&owner));
    if (start >= end) return false;
    unsigned index = (unsigned)((start - RELIEFNT_USER_BASE) / PAGE_SIZE);
    assert(index < 3);
    *page = start;
    *phys = (index + 1) * PAGE_SIZE;
    *flags = permissions[index];
    return true;
}

int page_cache_owns(uint64_t phys)
{ (void)phys; return 0; }

bool mm_page_mark_lazy_free(uint64_t phys)
{
    unsigned index = (unsigned)(phys / PAGE_SIZE - 1);
    assert(index < 3);
    if (advised[index]) return false;
    advised[index] = true;
    return true;
}

bool mm_page_cancel_lazy_free(uint64_t phys)
{
    unsigned index = (unsigned)(phys / PAGE_SIZE - 1);
    assert(index < 3 && advised[index]);
    advised[index] = false;
    ++cancelled;
    return true;
}

bool address_space_protect_user_page(struct address_space *as, uint64_t page,
                                     uint64_t flags)
{
    assert(as == sched_task_as(&owner));
    unsigned index = (unsigned)((page - RELIEFNT_USER_BASE) / PAGE_SIZE);
    assert(index < 3 && advised[index]);
    assert(!(flags & RELIEFNT_PAGE_WRITABLE) && (flags & RELIEFNT_PAGE_COW));
    if (protections++ == fail_at) return false;
    permissions[index] = flags;
    return true;
}

void smp_flush_tlb_for_root(uint64_t root)
{
    assert(root == 0x1000);
    ++flushes;
}
void memory_event_add(enum memory_event event, uint64_t count)
{
    assert(event == MEMORY_EVENT_PGLAZYFREE);
    marked_events += count;
}
void task_unmap_pages(struct task *task, uint64_t start, uint64_t end)
{ (void)task; (void)start; (void)end; abort(); }

int main(void)
{
    sched_task_as(&owner)->cr3 = 0x1000;
    for (fail_at = 0; fail_at <= 3; ++fail_at) {
        protections = flushes = marked_events = cancelled = 0;
        for (unsigned i = 0; i < 3; ++i) {
            advised[i] = false;
            permissions[i] = RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC;
        }
        int rc = madvise_free_piece(&owner, RELIEFNT_USER_BASE,
                                    RELIEFNT_USER_BASE + 3 * PAGE_SIZE);
        assert(rc == (fail_at < 3 ? -RELIEFOS_EACCES : 0));
        assert(cancelled == (fail_at < 3));
        assert(marked_events == fail_at && flushes == (fail_at != 0));
        for (unsigned i = 0; i < 3; ++i) {
            assert(advised[i] == (i < fail_at));
            assert(!!(permissions[i] & RELIEFNT_PAGE_WRITABLE) == (i >= fail_at));
        }
    }
    assert(!madvise_free_piece(&owner, RELIEFNT_USER_BASE,
                               RELIEFNT_USER_BASE + 3 * PAGE_SIZE));
    assert(protections == 3 && marked_events == 3 && flushes == 1);
    puts("PASS MADV_FREE protection failure rolls back advice and retires earlier translations");
    return 0;
}
