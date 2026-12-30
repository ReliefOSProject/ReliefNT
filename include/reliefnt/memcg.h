/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_MEMCG_H
#define RELIEFNT_MEMCG_H

#include <reliefnt/mm.h>

struct cgroup;
struct trap_frame;

enum memcg_kind {
    MEMCG_ANON, MEMCG_FILE, MEMCG_SHMEM, MEMCG_PAGETABLE, MEMCG_KERNEL, MEMCG_SLAB,
    MEMCG_KIND_COUNT,
};

/* A resident page or swap slot retains its group until its final release.
 * The identity stores the charge class in the three low aligned bits. */
#define MEMCG_KIND_MASK 7u
#define MEMCG_PAGE_SIZE 4096u

bool cgroup2_memory_charge(struct task_struct *task, uint32_t pages, enum memcg_kind kind,
                           uintptr_t *charge) __attribute__((weak));
bool cgroup2_memory_recharge(struct task_struct *task, uintptr_t old, bool force,
                              uintptr_t *charge) __attribute__((weak));
/** @brief Reserve a hierarchical swap charge for a resident page.
 * @param resident Retained page's tagged memcg identity.
 * @param charge Receives the slot's owned tagged identity, or zero if uncharged.
 * @return False if this charge would exceed an applicable swap limit.
 */
bool cgroup2_swap_charge(uintptr_t resident, uintptr_t *charge) __attribute__((weak));
/** @brief Test whether the selected reclaim domain has room for a swap page. */
bool cgroup2_swap_has_room(const struct cgroup *group) __attribute__((weak));
/** @brief Report that a charged resident page could not obtain a system swap slot. */
void cgroup2_swap_report_full(uintptr_t resident) __attribute__((weak));
/** @brief Drop the swap charge and its group reference at final slot release. */
void cgroup2_swap_release(uintptr_t charge) __attribute__((weak));
bool cgroup2_memory_charge_slab(size_t bytes, uintptr_t *charge) __attribute__((weak));
void cgroup2_memory_uncharge_slab(uintptr_t charge, size_t bytes) __attribute__((weak));
void cgroup2_memory_uncharge(uintptr_t charge, uint32_t pages) __attribute__((weak));
void cgroup2_memory_fault_begin(struct task_struct *task) __attribute__((weak));
int cgroup2_memory_fault_pressure(struct task_struct *task) __attribute__((weak));
bool cgroup2_memory_charge_belongs(uintptr_t charge, const struct cgroup *target)
    __attribute__((weak));
bool cgroup2_memory_task_belongs(const struct task_struct *task, const struct cgroup *target)
    __attribute__((weak));
void cgroup2_memory_report_oom_kill(const struct task_struct *task) __attribute__((weak));
bool cgroup2_memory_reclaim_needed(struct cgroup *group, uint64_t threshold)
    __attribute__((weak));
struct memcg_high_work {
    uint64_t bytes;
    uint64_t throttle_until;
    uint32_t owner_id;
};

/** @brief Borrow the scheduler-private memory.high work of a pinned task. */
struct memcg_high_work *sched_memcg_high_work(struct task_struct *task) __attribute__((weak));
/** @brief Test whether allocator work is pending before direct user return. */
bool cgroup2_memory_high_pending(struct task_struct *task) __attribute__((weak));
/** @brief Reclaim or delay the selected allocator under the outer writer.
 * @return True when the current task was parked and needs rescheduling.
 */
bool cgroup2_memory_high_handle(struct task_struct *task, const struct trap_frame *frame)
    __attribute__((weak));

uint64_t mm_alloc_charged_pages(struct task_struct *task, uint32_t pages, enum memcg_kind kind)
    __attribute__((weak));
/** @brief Allocate an accounted file page initialized from verified file data.
 * @param data Kernel bytes available for the copy. @param length Bytes through
 * EOF, from one to MEMCG_PAGE_SIZE. The remainder is cleared before return.
 * @return Owned page or zero. No reclaim or provider I/O.
 */
uint64_t mm_alloc_file_page_copy(const void *data, uint32_t length) __attribute__((weak));
uint64_t mm_alloc_swapin_page(struct task_struct *task, uintptr_t old, bool force)
    __attribute__((weak));
uintptr_t mm_page_charge(uint64_t physical) __attribute__((weak));

static inline bool mm_page_charged_to(uint64_t physical, const struct cgroup *target)
{
    return !target || (mm_page_charge && cgroup2_memory_charge_belongs &&
        cgroup2_memory_charge_belongs(mm_page_charge(physical), target));
}

static inline uint64_t mm_alloc_accounted_pages(struct task_struct *task, uint32_t pages, enum memcg_kind kind)
{
    return mm_alloc_charged_pages ? mm_alloc_charged_pages(task, pages, kind) : mm_alloc_pages(pages);
}

static inline uint64_t mm_alloc_accounted_page(struct task_struct *task, enum memcg_kind kind)
{
    return mm_alloc_charged_pages ? mm_alloc_charged_pages(task, 1, kind) : mm_alloc_page();
}

#endif
