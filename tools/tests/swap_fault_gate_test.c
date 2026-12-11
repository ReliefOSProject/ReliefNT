/* SPDX-License-Identifier: Apache-2.0 */
/* Real trap dispatcher, execution gate and paging code; disk transport alone
 * is replaced. Including the dispatcher exposes its private fault spinlock to
 * this boundary fixture without adding test instrumentation to production. */
#define main private_fault_fixture_main
#include "private_fault_dispatch_test.c"
#undef main
#include "../../arch/x86_64/interrupt/idt.c"
#include "../../mm/swap/internal.h"
#ifndef SWAP_STORAGE_CONTENDED
#define SWAP_STORAGE_CONTENDED (-4100)
#endif

#ifndef GATE_MEDIA_PAGES
#define GATE_MEDIA_PAGES 4
#endif
static uint8_t gate_media[GATE_MEDIA_PAGES][4096];
static unsigned gate_reads, gate_writes;
static bool gate_contended;
static unsigned gate_sleeps;

/** @brief Use the modeled scheduler tick for CPU accounting in trap tests.
 * @return Elapsed microseconds in the fixture clock.
 */
uint64_t fair_now(void)
{
    return time_ticks() * (1000000u / RELIEFNT_TICK_HZ);
}

/** @brief Reject filesystem writeback in the read/fault-only storage model.
 * @param node Unexpected inode. @param start First byte. @param end End of range.
 * @return Never. The fixture does not create dirty file pages.
 */
int storage_sync_file(const struct storage_node *node, uint64_t start, uint64_t end)
{
    (void)node;
    (void)start;
    (void)end;
    abort();
}

#ifndef PRESSURE_REAL_FIXTURE
/* The storage-contention control models one wait with the dispatcher unlocked. */
int memory_fault_storage_wait(struct task *task, uint64_t observed)
{
    assert(task == current && observed == 0 && !user_page_fault_lock.state &&
           writer_owned() && execution_depth[cpu] == 1 && !reader_owned());
    sched_sleep_current_until(time_ticks() + 1u); return -EAGAIN;
}

/** @brief Model timed blocking until the next scheduler tick.
 * @param wake_tick Expected absolute wake tick; the production trap owns writer.
 */
void sched_sleep_current_until(uint64_t wake_tick)
{
    assert(writer_owned() && wake_tick == 1 && live_frame && live_frame->rip == RELIEFNT_USER_BASE + 0x1000);
    current->state = TASK_BLOCKED;
    current->wake_tick = wake_tick;
    ++gate_sleeps;
}
#endif

/** @brief Expose the current task as the only scheduler-table owner.
 * @param index Task-table index. @return Current task or NULL after it.
 */
#ifndef PRESSURE_CUSTOM_TASK_TABLE
#ifdef PRESSURE_REPORTING_FIXTURE
static struct task *reporting_peer;
struct task *sched_task_at(uint32_t index)
{ return index==0 ? current : index==1 ? reporting_peer : NULL; }
#else
struct task *sched_task_at(uint32_t index) { return index ? NULL : current; }
#endif
#endif

/** @brief No futex waiters exist in the trap fixture.
 * @param physical Candidate frame. @return False.
 */
#ifndef PRESSURE_REPORTING_FIXTURE
bool futex_swap_pinned(uint64_t physical) { (void)physical; return false; }
#endif

/** @brief Snapshot a host frame's fixture PMM reference count.
 * @param phys Aligned physical frame. @return Current count, or zero if free.
 */
uint32_t mm_page_refcount(uint64_t phys)
{
    uint32_t result = 0;
    pthread_mutex_lock(&page_mutex);
    for (unsigned i = 0; i < FAULT_FIXTURE_PAGES; ++i)
        if (pages[i].phys == phys) { result = pages[i].refs; break; }
    pthread_mutex_unlock(&page_mutex);
    return result;
}

/** @brief Release one fixture frame under its reference lock.
 * @param phys Owned physical frame. @return True when the frame became free.
 */
bool mm_free_page_reclaimed(uint64_t phys)
{
    pthread_mutex_lock(&page_mutex);
    unsigned i;
    for (i = 0; i < FAULT_FIXTURE_PAGES && (!pages[i].refs || pages[i].phys != phys); ++i) { }
    assert(i < FAULT_FIXTURE_PAGES);
    bool freed = !--pages[i].refs;
    if (freed) { free((void *)(uintptr_t)phys); pages[i].phys = 0; --live_pages; }
    pthread_mutex_unlock(&page_mutex);
    return freed;
}

/** @brief Exercise the backend's reentrant gate contract around a memory disk.
 * @param area Retained fixture swap area. @param page Logical slot page.
 * @param physical Caller-owned physical frame. @param write Direction.
 * @return Zero; assertions check actual writer depth, IRQs and fault spinlock.
 */
int swap_backend_page_io(struct swap_area *area, uint32_t page,
                         uint64_t physical, bool write)
{
    assert(area && page < GATE_MEDIA_PAGES && physical);
    assert(writer_owned() && execution_depth[cpu] == 1 && !reader_owned());
    assert(!irq_flags && !user_page_fault_lock.state);
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    assert(writer_owned() && execution_depth[cpu] == 2 && !irq_flags);
    if (!write && gate_contended) {
        kernel_execution_unlock_irqrestore(flags);
        return SWAP_STORAGE_CONTENDED;
    }
    if (write) { memcpy(gate_media[page], mm_phys_to_virt(physical), 4096); ++gate_writes; }
    else { memcpy(mm_phys_to_virt(physical), gate_media[page], 4096); ++gate_reads; }
    kernel_execution_unlock_irqrestore(flags);
    assert(execution_depth[cpu] == 1 && !irq_flags);
    return 0;
}

/** @brief Verify user-trap page-in occurs outside the fault spinlock.
 * @return Zero after byte preservation, lock and scheduling assertions hold.
 */
#ifndef SWAP_FAULT_GATE_FIXTURE_ENTRY
#define SWAP_FAULT_GATE_FIXTURE_ENTRY main
#endif
int SWAP_FAULT_GATE_FIXTURE_ENTRY(void)
{
    nx_enabled = true;
    page_cache_init();
    uint8_t header[4096] = {0}; header[1024] = 1; header[1028] = 3;
    memcpy(header + 4086, "SWAPSPACE2", 10);
    struct swap_area *area = NULL;
    assert(!swap_area_create(header, sizeof(header), 4, 1, &area));
    assert(!swap_area_publish(area));
    struct task *task = new_task();
    const uint64_t va = RELIEFNT_USER_BASE + 0x50000;
    task->vmas[0] = (struct task_vma){.used = 1, .start = va, .end = va + 4096,
        .prot = LINUX_PROT_READ | LINUX_PROT_WRITE,
        .flags = TASK_VMA_FLAG_PRIVATE | TASK_VMA_FLAG_ANON};
    uint64_t frame = mm_alloc_page();
    assert(frame);
    memset(mm_phys_to_virt(frame), 0x6d, 4096);
    assert(address_space_map_user_page(sched_task_as(task), va, frame,
                                       RELIEFNT_PAGE_WRITABLE | RELIEFNT_PAGE_NOEXEC));
    cpu = 0; current = task; current_task[0] = task; current_pid[0] = task->pid;
    uint64_t irq;
    kernel_execution_lock_irqsave(&irq);
    assert(swap_try_evict(sched_task_as(task), va) == 1);
    kernel_execution_unlock_irqrestore(irq);
    struct fault_work work = {task, va, 6, 0x23, 0, NULL, 0};
    gate_contended = true;
    run_fault(&work);
    assert(!atomic_load(&signals) && gate_sleeps == 1 && task->state == TASK_BLOCKED);
    assert(paging_user_entry_kind(sched_task_as(task), va) == PAGING_USER_ENTRY_SWAP);
    assert(!writer_owned() && work.result == &next_task);
    gate_contended = false; /* Model the other owner completing before wake. */
    run_fault(&work);
    frame = address_space_user_page_phys(sched_task_as(task), va);
    assert(frame && address_space_user_page_writable(sched_task_as(task), va));
    for (unsigned i = 0; i < 4096; ++i) assert(((uint8_t *)mm_phys_to_virt(frame))[i] == 0x6d);
    assert(gate_reads == 1 && gate_writes == 1 && !atomic_load(&signals));
    assert(work.result == &next_task && !writer_owned() && !user_page_fault_lock.state && !irq_flags);
    destroy_task(task);
    assert(!live_pages && !swap_area_unpublish(area));
    swap_area_destroy(area);
    /* Exercise both ELF-style cached pages and ordinary mmap's uncached
     * backing path through the actual file fault and hardware dispatcher. */
    for (unsigned mode = 0; mode < 3; ++mode) {
        bool cached = mode != 0;
        struct storage_node node = {.type=RELIEFOS_FS_TYPE_FILE, .flags=STORAGE_NODE_FLAG_FAT32,
                                    .first_cluster=90+mode, .volume_id=3, .size=4096};
        memset(file_bytes, 0x4a + mode, sizeof(file_bytes));
        struct vfs_exec_source *source = exec_fixture_open(&node);
        if (mode == 2) {
            struct storage_node partial = node;
            partial.size = 1024;
            uint64_t warm = warm_file(source, partial, 0);
            page_cache_release(warm);
        }
        task = file_task(source, node, va, 0, node.size,
            TASK_VMA_FLAG_FILE | TASK_VMA_FLAG_LAZY | TASK_VMA_FLAG_PRIVATE |
            (cached ? TASK_VMA_FLAG_SHARED_FILE : TASK_VMA_FLAG_MMAP), LINUX_PROT_READ);
        work = (struct fault_work){task, va, 4, 0x23, 0, NULL, 0};
        unsigned baseline = live_pages, sleeps = gate_sleeps, reads = atomic_load(&provider_reads);
        provider_read_error = -EAGAIN;
        /* Syscall usercopy prefaults use the same backing before the outer
         * ring-3 fault dispatcher owns a wait. They must preserve contention
         * and release every failed frame/cache reservation before returning. */
        cpu=0;current=task;current_task[0]=task;current_pid[0]=task->pid;
        kernel_execution_lock_irqsave(&irq);
        for(unsigned retry=0;retry<3;++retry) {
            assert(syscall_handle_user_page_fault_detailed(va,4,false)==-EAGAIN);
            assert(live_pages==baseline && !address_space_user_page_phys(sched_task_as(task),va));
        }
        kernel_execution_unlock_irqrestore(irq);
        run_fault(&work);
        assert(!atomic_load(&signals) && gate_sleeps == sleeps + 1 && task->state == TASK_BLOCKED);
        assert(live_pages == baseline && atomic_load(&provider_reads) == reads &&
               !address_space_user_page_phys(sched_task_as(task), va));
        provider_read_error = 0;
        run_fault(&work);
        frame = address_space_user_page_phys(sched_task_as(task), va);
        assert(frame && !atomic_load(&signals) && !user_page_fault_lock.state);
        for (unsigned i = 0; i < 4096; ++i)
            assert(((uint8_t *)mm_phys_to_virt(frame))[i] == 0x4a + mode);
        destroy_task(task);
        vfs_exec_source_put(source);
        (void)page_cache_reclaim(UINT32_MAX);
        assert(!live_pages);
    }
    struct storage_node denied_node = {.type=RELIEFOS_FS_TYPE_FILE, .flags=STORAGE_NODE_FLAG_FAT32,
                                       .first_cluster=93, .volume_id=3, .size=4096};
    struct vfs_exec_source *denied_source = exec_fixture_open(&denied_node);
    task = file_task(denied_source, denied_node, va, 0, denied_node.size,
        TASK_VMA_FLAG_FILE | TASK_VMA_FLAG_LAZY | TASK_VMA_FLAG_MMAP, LINUX_PROT_READ);
    work = (struct fault_work){task, va, 4, 0x23, 0, NULL, 0};
    provider_read_error = -EAGAIN;
    run_fault(&work);
    unsigned sleeps = gate_sleeps;
    assert(!atomic_load(&signals) && task->state == TASK_BLOCKED);
    task->vmas[0].prot = LINUX_PROT_NONE;
    provider_read_error = 0;
    run_fault(&work);
    assert(atomic_load(&signals) == 1 && gate_sleeps == sleeps &&
           !address_space_user_page_phys(sched_task_as(task), va));
    task->vmas[0].prot = LINUX_PROT_READ;
    provider_read_error = -EIO;
    run_fault(&work);
    assert(atomic_load(&signals) == 2 && gate_sleeps == sleeps &&
           !address_space_user_page_phys(sched_task_as(task), va));
    provider_read_error = 0;
    destroy_task(task);
    vfs_exec_source_put(denied_source);
    assert(!live_pages);
    puts("PASS real user trap: contention schedules, then page-in preserves bytes and gate boundaries");
    puts("PASS file faults: cold/cache/refresh prefault EAGAIN rollback, full retry, changed permissions and terminal I/O");
    return 0;
}
