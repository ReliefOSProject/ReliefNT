#include "memory_internal.h"
#include <reliefnt/fuse.h>
#include <reliefnt/futex.h>
#include <reliefnt/heap.h>
#include <reliefnt/memory_pressure.h>
#include <reliefnt/memory_stats.h>
#include <reliefnt/swap.h>
#include <linux/errno.h>

/* Partial standalone memory fixtures may omit the PMM or VM statistics. */
extern bool mm_page_mark_lazy_free(uint64_t) __attribute__((weak));
extern bool mm_page_lazy_free_exclusive(uint64_t) __attribute__((weak));
extern bool mm_page_cancel_lazy_free(uint64_t) __attribute__((weak));
extern void memory_event_add(enum memory_event, uint64_t) __attribute__((weak));

/** @brief Validate a mincore interval against VMAs and the implicit stack.
 * @param task Pinned user MM. @param addr Aligned first byte.
 * @param len Byte count. @param end_out Optional rounded exclusive end.
 * @return Zero or negative EINVAL/ENOMEM without allocating user pages.
 */
static int mm_validate_range(struct task *task, uint64_t addr, uint64_t len,
                             uint64_t *end_out);


/** @brief Revoke complete pages beyond EOF from every alias of a backing inode.
 * @param task User task whose retained file VMAs are protected by execution ownership.
 * @param node Backing inode identity, which may omit anonymous-path decoration.
 * @param size Committed nonnegative file size in bytes.
 * Includes shared and private COW pages. MEMFD describes the anonymous path,
 * not a separate tmpfs inode; volume, inode number and other flags still match.
 */
void syscall_mm_truncate_file(struct task *task, const struct storage_node *node, uint64_t size)
{
    uint64_t hole = align_up_page(size);
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (!vma || !vma->used || !(vma->flags & TASK_VMA_FLAG_FILE)) continue;
        const struct storage_node *file = &vma->file_node;
        if (node->flags & STORAGE_NODE_FLAG_TMPFS) {
            if (file->volume_id != node->volume_id || file->first_cluster != node->first_cluster ||
                ((file->flags ^ node->flags) & ~STORAGE_NODE_FLAG_MEMFD)) continue;
        } else if (!page_cache_same_inode(file, node)) continue;
        uint64_t skip = hole > vma->file_offset ? hole - vma->file_offset : 0;
        if (skip < vma->end - vma->start)
            task_unmap_pages(task, vma->start + skip, vma->end);
    }
}

/** @brief Protect every resident alias of a cache page selected for writeback.
 * Holds the execution writer across PTE changes and the final TLB shootdown.
 * A mapped process can only resume writing after the next dirty notification.
 */
void syscall_mm_writeprotect_file(uint32_t volume, const struct storage_node *node,
                                 uint64_t start, uint64_t end)
{
    bool changed = false;
    for (uint32_t t = 0; ; ++t) {
        struct task *task = sched_task_at(t);
        if (!task) break;
        if (task->kind != TASK_KIND_USER || (task->flags & TASK_FLAG_RESOURCES_RELEASED))
            continue;
        struct address_space *as = sched_task_as(task);
        for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
            const struct task_vma *vma = sched_task_vma_at(task, i);
            if (!vma || !vma->used || !(vma->flags & TASK_VMA_FLAG_SHARED_FILE) ||
                !(vma->flags & TASK_VMA_FLAG_SHARED) ||
                vma->file_node.volume_id != volume ||
                (node && !page_cache_same_inode(&vma->file_node, node))) continue;
            uint64_t offset = vma->file_offset, size = vma->end - vma->start;
            if (end <= offset || (start > offset && start - offset >= size)) continue;
            uint64_t cursor = vma->start + (start > offset ? align_down_page(start - offset) : 0);
            uint64_t limit = vma->start + (end - offset < size ? end - offset : size);
            uint64_t page, phys;
            while (address_space_user_entry_next(as, cursor, limit, &page, &phys, NULL)) {
                if (phys && page_cache_writeback_pending(phys))
                    changed |= address_space_rearm_shared_write(as, page);
                cursor = page + PAGE_SIZE;
            }
        }
    }
    if (changed) smp_flush_user_tlb();
}

/* The writer excludes new aliases across both passes. Pins and protected
 * instructions keep their mappings, even when another group owns the page. */
bool syscall_mm_unmap_file_page(const struct storage_node *node, uint64_t offset,
    uint64_t physical, bool (*exclude)(const struct address_space *, uint64_t))
{
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (uint32_t t = 0;; ++t) {
            struct task *task = sched_task_at(t);
            if (!task) break;
            if (task->kind != TASK_KIND_USER || (task->flags & TASK_FLAG_RESOURCES_RELEASED))
                continue;
            struct address_space *as = sched_task_as(task);
            for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
                const struct task_vma *vma = sched_task_vma_at(task, i);
                if (!vma || vma->used != 1 || !(vma->flags & TASK_VMA_FLAG_FILE) ||
                    !page_cache_same_inode(node, &vma->file_node) ||
                    offset < vma->file_offset || offset - vma->file_offset >= vma->end - vma->start)
                    continue;
                uint64_t page = vma->start + offset - vma->file_offset;
                if (address_space_user_page_phys(as, page) != physical) continue;
                if (pass) task_unmap_pages(task, page, page + PAGE_SIZE);
                else if ((exclude && exclude(as, page)) || (vma->flags & TASK_VMA_FLAG_LOCKED) ||
                    mm_context_lock_intent_intersects(as, page, page + PAGE_SIZE)) return false;
            }
        }
    }
    return true;
}

/** @brief Check a rounded residency interval and its implicit stack coverage.
 * @param task Execution-owned user MM. @param addr Aligned first byte.
 * @param len Requested bytes. @param end_out Optional exclusive rounded end.
 * @return Zero or negative EINVAL/ENOMEM.
 */
static int mm_validate_range(struct task *task, uint64_t addr, uint64_t len,
                             uint64_t *end_out)
{
    if (addr & (PAGE_SIZE - 1ULL)) return -RELIEFOS_EINVAL;
    if (!task || addr >= RELIEFNT_USER_TOP || len > UINT64_MAX - (PAGE_SIZE - 1ULL))
        return -RELIEFOS_ENOMEM;
    uint64_t mapped_len = align_up_page(len);
    if (mapped_len > RELIEFNT_USER_TOP - addr) return -RELIEFOS_ENOMEM;
    uint64_t end = addr + mapped_len;
    if (mapped_len && addr < RELIEFNT_USER_BASE) return -RELIEFOS_ENOMEM;
    const struct task_address_space_state *mm = sched_task_mm(task);
    uint64_t low = mm->initial_stack_low ? mm->initial_stack_low : task->stack_low;
    uint64_t top = mm->initial_stack_top ? mm->initial_stack_top : task->stack_top;
    for (uint64_t page = addr; page < end;) {
        struct task_vma *vma = task_vma_containing(task, page, page + PAGE_SIZE);
        if (vma) page = vma->end < end ? vma->end : end;
        else if (low && page >= low && page < top) page = top < end ? top : end;
        else return -RELIEFOS_ENOMEM;
    }
    if (end_out) *end_out = end;
    return 0;
}

/** @brief Synchronize the file offsets covered by the requested user interval.
 * Linux allows flags zero and uses the page cache for deferred MS_ASYNC.
 */
int64_t syscall_mm_msync(uint64_t addr, uint64_t len, uint64_t flags)
{
    struct task *task = sched_current_task();
    flags = (uint32_t)flags;
    if ((addr & (PAGE_SIZE - 1)) || (flags & ~(uint64_t)(LINUX_MS_ASYNC | LINUX_MS_INVALIDATE |
                                        LINUX_MS_SYNC)) ||
        ((flags & LINUX_MS_ASYNC) && (flags & LINUX_MS_SYNC))) {
        return -RELIEFOS_EINVAL;
    }
    if (len > UINT64_MAX - (PAGE_SIZE - 1)) return -RELIEFOS_ENOMEM;
    uint64_t mapped_len = align_up_page(len);
    if (mapped_len > UINT64_MAX - addr) return -RELIEFOS_ENOMEM;
    if (!mapped_len) return 0;
    if (!task) return -RELIEFOS_ENOMEM;
    uint64_t end = addr + mapped_len;
    const struct task_address_space_state *mm = sched_task_mm(task);
    uint64_t stack_low = mm->initial_stack_low ? mm->initial_stack_low : task->stack_low;
    uint64_t stack_top = mm->initial_stack_top ? mm->initial_stack_top : task->stack_top;
    int ret = 0;
    for (uint64_t page = addr; page < end && page < RELIEFNT_USER_TOP;) {
        struct task_vma *vma = task_vma_containing(task, page, page + PAGE_SIZE);
        if (!vma) {
            if (stack_low && page >= stack_low && page < stack_top) {
                page = stack_top;
                continue;
            }
            ret = -RELIEFOS_ENOMEM;
            if (flags == LINUX_MS_ASYNC) return ret;
            uint64_t next = stack_low > page && stack_low < end ? stack_low : end;
            for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
                const struct task_vma *other = sched_task_vma_at(task, i);
                if (other && other->used && other->start > page && other->start < next)
                    next = other->start;
            }
            page = next;
            continue;
        }
        if ((flags & LINUX_MS_INVALIDATE) && (vma->flags & TASK_VMA_FLAG_LOCKED))
            return -RELIEFOS_EBUSY;
        uint64_t next = vma->end < end ? vma->end : end;
        if ((flags & LINUX_MS_SYNC) && (vma->flags & TASK_VMA_FLAG_SHARED_FILE) &&
            (vma->flags & TASK_VMA_FLAG_SHARED)) {
            uint64_t first = vma->file_offset + (page - vma->start);
            int rc;
#ifdef CONFIG_FUSE_FS
            if (vma->file_node.flags&STORAGE_NODE_FLAG_FUSE)
                rc=fuse_mmap_sync(task_file_description(vma->mapping_file),first,first+(next-page));
            else
#endif
                rc=storage_sync_file(&vma->file_node,first,first+(next-page));
            if (rc) return rc;
        }
        page = next;
    }
    return end > RELIEFNT_USER_TOP ? -RELIEFOS_ENOMEM : ret;
}

#ifdef CONFIG_SWAP
/* This task-owned lookup operand survives only matching syscall retries. */
struct mincore_progress { uint64_t addr, len, vec, end, next; };
#endif

/** @brief Snapshot PTE and backing-cache residency into a validated user vector.
 * @param addr Aligned first user page. @param len Requested byte length.
 * @param vec User output with one byte per rounded page.
 * @return Zero, negative EINVAL/ENOMEM/EFAULT, or a scoped prerequisite retry
 * marker consumed by syscall entry; residency may change after the snapshot.
 */
int64_t syscall_mm_mincore(uint64_t addr, uint64_t len, uint64_t vec)
{
    struct task *task = sched_current_task();
    uint64_t end;
#ifdef CONFIG_SWAP
    struct mincore_progress local={0},*progress=&local;
    struct task_lookup_path *slot=NULL;
    int ret=task_lookup_scope_next(task,&slot);
    if(ret)return ret;
    if(slot && slot->name) {
        if(slot->flags!=MINCORE_PROGRESS_KIND)return -RELIEFOS_EINVAL;
        progress=(struct mincore_progress *)slot->name;
        if(progress->addr!=addr || progress->len!=len || progress->vec!=vec)return -RELIEFOS_EINVAL;
        end=progress->end;
    } else {
        ret=mm_validate_range(task,addr,len,&end);
        if(ret<0)return ret;
        uint64_t count=(end-addr)/PAGE_SIZE;
        if(!count)return 0;
        if(vec<RELIEFNT_USER_BASE || vec>=RELIEFNT_USER_TOP || count>RELIEFNT_USER_TOP-vec)
            return -RELIEFOS_EFAULT;
        if(slot) {
            progress=kernel_malloc(sizeof(*progress));if(!progress)return -RELIEFOS_ENOMEM;
            slot->name=(char *)progress;slot->flags=MINCORE_PROGRESS_KIND;
        }
        *progress=(struct mincore_progress){addr,len,vec,end,0};
    }
#else
    int ret = mm_validate_range(task, addr, len, &end);
    if (ret < 0) return ret;
#endif
    uint64_t pages = (end - addr) / PAGE_SIZE;
    if (!pages) return 0;
#ifndef CONFIG_SWAP
    if (!user_range_writable(vec, pages)) return -RELIEFOS_EFAULT;
#endif
    uint8_t *out = (uint8_t *)(uintptr_t)vec;
    uint64_t i=0;
#ifdef CONFIG_SWAP
    i=progress->next;
#endif
    while(i<pages) {
        uint64_t count=pages-i;
#ifdef CONFIG_SWAP
        /* One output page can be restored with a single ordinary frame. A
         * completed page may subsequently be evicted without losing progress. */
        uint64_t page_bytes=PAGE_SIZE-((vec+i)&(PAGE_SIZE-1ULL));
        if(count>page_bytes)count=page_bytes;
        /* Check only the not-yet-reported interval after a real retry; the
         * original admission already checked the entire target VMA range. */
        ret=mm_validate_range(task,addr+i*PAGE_SIZE,count*PAGE_SIZE,NULL);
        if(ret<0)return ret;
        ret=swap_prepare_user_range(task,vec+i,count,true);
        if(ret==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
        if(ret==-ENOMEM && slot)return KERNEL_SYSCALL_MINCORE_RECLAIM;
        if(ret<0)return -RELIEFOS_EFAULT;
        if(!user_range_writable(vec+i,count)) {
            /* user_range_writable collapses a valid demand/COW allocation
             * shortage into false. Preserve it for the existing scoped
             * reclaim path, then revalidate before writing the output. */
            uint64_t output=vec+i;
            uint64_t error=6u;
            if(paging_user_entry_kind(sched_task_as(task),output)==PAGING_USER_ENTRY_RESIDENT)
                error|=1u;
            int fault=syscall_handle_user_page_fault_detailed(output,error,false);
            if(fault==-ENOMEM && slot)return KERNEL_SYSCALL_MINCORE_RECLAIM;
            if(fault<=0 || !user_range_writable(output,count))return -RELIEFOS_EFAULT;
        }
#endif
        uint64_t limit=i+count;
        for(;i<limit;++i) {
        uint64_t page = addr + i * PAGE_SIZE;
        bool resident = address_space_user_page_phys(sched_task_as(task), page) != 0;
        struct task_vma *vma = task_vma_containing(task, page, page + PAGE_SIZE);
        if (!resident && vma && (vma->flags & TASK_VMA_FLAG_SYSV_SHM))
            resident = sysv_shm_page_resident(vma, page);
        if (!resident && vma &&
            (vma->flags & (TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_SHARED)) ==
                (TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_SHARED))
            resident = mm_shared_resident(sched_task_as(task), page);
        if (!resident && vma && (vma->flags & TASK_VMA_FLAG_FILE)) {
            uint64_t offset = vma->file_offset + page - vma->start;
            if (vma->file_node.flags & STORAGE_NODE_FLAG_TMPFS)
                resident = storage_tmpfs_page_resident(&vma->file_node, offset);
            else {
                uint64_t phys;
                if (!page_cache_lookup(&vma->file_node, offset, &phys)) {
                    resident = true;
                    page_cache_release(phys);
                }
            }
        }
        out[i] = resident ? 1u : 0u;
        }
#ifdef CONFIG_SWAP
        progress->next=i;
#endif
    }
    return 0;
}

#ifdef CONFIG_SWAP
/** @brief Reclaim for an admitted mincore output and retry in the same writer.
 * @param task Current live task with its own lookup continuation.
 * @param frame Borrowed syscall registers. @return mincore result, retry marker,
 * blocked marker, or terminal EFAULT. No borrowed MM, PTE or lookup pointer
 * survives this call; the timed wait is published before writer release.
 */
int64_t syscall_mm_mincore_reclaim(struct task *task, const struct trap_frame *frame)
{
    if (!task || task!=sched_current_task() || !frame || frame->rax!=LINUX_SYS_MINCORE ||
        frame->rip<2 || !kernel_execution_is_outermost()) return -RELIEFOS_EFAULT;
    struct task_lookup_path *slot=task_lookup_scope_at(task,0);
    if (!slot || slot->flags!=MINCORE_PROGRESS_KIND || !slot->name) return -RELIEFOS_EFAULT;
    const struct mincore_progress *p=(const struct mincore_progress *)slot->name;
    if (p->addr!=frame->rdi || p->len!=frame->rsi || p->vec!=frame->rdx ||
        p->end<p->addr || ((p->end-p->addr)&(PAGE_SIZE-1ULL)) ||
        p->next>=(p->end-p->addr)/PAGE_SIZE || p->vec>=RELIEFNT_USER_TOP ||
        p->next>=RELIEFNT_USER_TOP-p->vec) return -RELIEFOS_EFAULT;
    uint64_t address=p->vec+p->next;
    memory_reclaim_fault_scope_begin(task,frame->rip-2,address);
    int rc=memory_fault_oom(task,address);
    memory_reclaim_fault_scope_end();
    if (rc==-EAGAIN) return KERNEL_SYSCALL_BLOCKED;
    if (rc) return -RELIEFOS_EFAULT;
    /* Consume a released frame before another task can take it. The saved
     * scope carries only scalar progress; recheck the remaining VMA and PTE. */
    task_lookup_scope_begin(task,frame);
    return syscall_mm_mincore(frame->rdi,frame->rsi,frame->rdx);
}
#endif

/** @brief Set a core-dump opt-out on exactly one mapped interval.
 * @param task Current task with execution ownership. @param start First page.
 * @param end Exclusive end. @param vma Covering explicit VMA, or NULL for the stack.
 * @param omit True for MADV_DONTDUMP, false for MADV_DODUMP.
 * @return Zero or negative errno. Unpublished splits never change the original.
 */
static int madvise_dump_piece(struct task *task, uint64_t start, uint64_t end,
                              struct task_vma *vma, bool omit)
{
    const uint32_t flag = TASK_VMA_FLAG_DONTDUMP;
    if (!vma) {
        if (!omit) return 0;
        vma = task_vma_free_slot(task);
        if (!vma) return -LINUX_ENOMEM;
        mm_context_vma_changed(sched_task_as(task));
        *vma = (struct task_vma){.used = 1, .start = start, .end = end,
            .flags = TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_PRIVATE | flag,
            .prot = LINUX_PROT_READ | LINUX_PROT_WRITE, .max_prot = LINUX_PROT_READ | LINUX_PROT_WRITE};
        return 0;
    }
    if (!omit && (vma->flags & (TASK_VMA_FLAG_DEVICE | TASK_VMA_FLAG_VVAR)))
        return -LINUX_EINVAL;
    if (!!(vma->flags & flag) == omit) return 0;

    struct task_vma original = *vma;
    bool left = start > original.start, right = end < original.end;
    if ((left || right) && (original.flags & TASK_VMA_FLAG_DEVICE) &&
        (!original.device_mapping || !device_mapping_info(original.device_mapping)->can_split))
        return -LINUX_EINVAL;

    struct task_vma *slices[2] = {0};
    uint64_t bounds[2][2] = {{original.start, start}, {end, original.end}};
    /* Table growth can move existing slots. Reserve capacity before copying. */
    uint32_t free_slots = 0, needed = (uint32_t)left + (uint32_t)right;
    for (uint32_t i = 0; needed && i < sched_task_vma_capacity(task); ++i)
        if (!sched_task_vma_at(task, i)->used) ++free_slots;
    while (free_slots < needed) {
        if (!sched_task_vma_at(task, sched_task_vma_capacity(task))) return -LINUX_ENOMEM;
        ++free_slots;
    }
    vma = task_vma_containing(task, start, start + PAGE_SIZE);
    mm_context_vma_changed(sched_task_as(task));
    for (unsigned i = 0; i < 2; ++i) {
        if (bounds[i][0] == bounds[i][1]) continue;
        struct task_vma *slot = task_vma_free_slot(task);
        *slot = original;
        slot->mapping_file = NULL;
        slot->exec_source = NULL;
        slot->device_mapping = NULL;
        slot->inode = NULL;
        slot->sysv_shm_attachment = NULL;
        slices[i] = slot;
        int rc = sched_task_vma_retain_file(slot, &original);
        if (!rc && original.device_mapping) {
            rc = device_mapping_get(original.device_mapping);
            if (!rc) slot->device_mapping = original.device_mapping;
        }
        if (rc) {
            for (unsigned j = 0; j <= i; ++j)
                if (slices[j]) task_vma_clear(slices[j]);
            return rc;
        }
        slot->inode = original.inode;
        storage_inode_retain(slot->inode);
        slot->start = bounds[i][0];
        slot->end = bounds[i][1];
        uint64_t offset = slot->start - original.start;
        if (slot->flags & TASK_VMA_FLAG_FILE) slot->file_offset += offset;
        if (slot->device_mapping) {
            slot->device_map_offset += offset;
            slot->device_physical = device_mapping_physical(slot->device_mapping, slot->device_map_offset);
            device_vma_open(slot);
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (!slices[i]) continue;
        slices[i]->sysv_shm_attachment = original.sysv_shm_attachment;
        sysv_shm_vma_split(slices[i]);
    }
    vma->start = start;
    vma->end = end;
    uint64_t offset = start - original.start;
    if (vma->flags & TASK_VMA_FLAG_FILE) vma->file_offset += offset;
    if (vma->device_mapping) {
        vma->device_map_offset += offset;
        vma->device_physical = device_mapping_physical(vma->device_mapping, vma->device_map_offset);
    }
    vma->flags = omit ? original.flags | flag : original.flags & ~flag;
    return 0;
}

/** @brief Preserve resident contents while relinquishing their backing on pressure.
 * @param task Live address-space owner under the execution writer.
 * @param start First private anonymous page. @param end Exclusive upper bound.
 * @return Zero or a negative errno after retiring any changed translations.
 * Already swapped leaves can release their slots immediately.
 */
static int madvise_free_piece(struct task *task, uint64_t start, uint64_t end)
{
    struct address_space *as = sched_task_as(task);
    uint64_t marked = 0;
    uint64_t page, phys, flags;
    int result = 0;
    while (address_space_user_entry_next(as, start, end, &page, &phys, &flags)) {
        if (!phys) {
            task_unmap_pages(task, page, page + PAGE_SIZE);
        } else if (!(flags & (RELIEFNT_PAGE_DEVICE | RELIEFNT_PAGE_SHARED)) &&
                   !page_cache_owns(phys) && mm_page_mark_lazy_free(phys)) {
            /* The COW path also mediates write access through kernel aliases.
             * A retained asynchronous alias already owns a frame reference. */
            if ((flags & RELIEFNT_PAGE_WRITABLE) &&
                !address_space_protect_user_page(as, page,
                    (flags & (RELIEFNT_PAGE_NOEXEC | RELIEFNT_PAGE_PROTNONE)) | RELIEFNT_PAGE_COW)) {
                mm_page_cancel_lazy_free(phys);
                result = -RELIEFOS_EACCES;
                break;
            }
            ++marked;
        }
        start = page + PAGE_SIZE;
    }
    if (marked) {
        smp_flush_tlb_for_root(as->cr3);
        if (memory_event_add) memory_event_add(MEMORY_EVENT_PGLAZYFREE, marked);
    }
    return result;
}

bool memory_reclaim_lazy_free_page(struct task *task, uint64_t page)
{
    struct address_space *as = sched_task_as(task);
    uint64_t phys = address_space_user_page_phys(as, page);
    if (!mm_page_lazy_free_exclusive || !mm_page_lazy_free_exclusive(phys)) return false;
    struct task_vma *vma = task_vma_containing(task, page, page + PAGE_SIZE);
    if ((vma && (vma->flags & TASK_VMA_FLAG_LOCKED)) ||
        mm_context_lock_intent_intersects(as, page, page + PAGE_SIZE) ||
        futex_swap_pinned(phys)) return false;

    /* The advice left this leaf write-protected. A writer through another
     * mapping would hold an extra frame reference or have cancelled advice. */
    phys = address_space_unmap_user_page(as, page);
    mm_context_vma_changed(as);
    smp_flush_tlb_for_root(as->cr3);
    bool released = mm_free_page_reclaimed(phys);
    if (released && memory_event_add) memory_event_add(MEMORY_EVENT_PGLAZYFREED, 1);
    return released;
}

/** @brief Discard mapped leaves or apply a supported non-destructive hint.
 * @param addr Aligned first user page. @param len Requested byte length.
 * @param advice Low 32-bit Linux advice. @return Zero or a negative errno;
 *         valid portions around holes may already have been discarded.
 */
int64_t syscall_mm_madvise(uint64_t addr, uint64_t len, uint64_t advice)
{
    struct task *task = sched_current_task();
    uint32_t behavior = (uint32_t)advice;
    switch (behavior) {
    case LINUX_MADV_NORMAL:
    case LINUX_MADV_RANDOM:
    case LINUX_MADV_SEQUENTIAL:
    case LINUX_MADV_WILLNEED:
    case LINUX_MADV_DONTNEED:
    case LINUX_MADV_DONTDUMP:
    case LINUX_MADV_DODUMP:
        break;
    case LINUX_MADV_FREE:
        if (!mm_page_mark_lazy_free || !mm_page_cancel_lazy_free) return -RELIEFOS_EOPNOTSUPP;
        break;
    case LINUX_MADV_DONTFORK:
    case LINUX_MADV_DOFORK:
    case LINUX_MADV_MERGEABLE:
    case LINUX_MADV_UNMERGEABLE:
    case LINUX_MADV_HUGEPAGE:
    case LINUX_MADV_NOHUGEPAGE:
    case LINUX_MADV_WIPEONFORK:
    case LINUX_MADV_KEEPONFORK:
    case LINUX_MADV_COLD:
    case LINUX_MADV_PAGEOUT:
    case LINUX_MADV_POPULATE_READ:
    case LINUX_MADV_POPULATE_WRITE:
    case LINUX_MADV_DONTNEED_LOCKED:
        return -RELIEFOS_EOPNOTSUPP;
    default:
        return -RELIEFOS_EINVAL;
    }
    if (addr & (PAGE_SIZE - 1ULL)) return -RELIEFOS_EINVAL;
    if (len > UINT64_MAX - (PAGE_SIZE - 1ULL)) return -RELIEFOS_EINVAL;
    uint64_t length = align_up_page(len);
    if (length > UINT64_MAX - addr) return -RELIEFOS_EINVAL;
    if (!length) return 0;
    if (!task || addr < RELIEFNT_USER_BASE || addr >= RELIEFNT_USER_TOP ||
        length > RELIEFNT_USER_TOP - addr) return -RELIEFOS_ENOMEM;
    uint64_t end = addr + length;
    uint64_t cursor = addr;
    bool hole = false;
    bool dump_hint = behavior == LINUX_MADV_DONTDUMP || behavior == LINUX_MADV_DODUMP;
    while (cursor < end) {
        struct task_vma *vma = task_vma_containing(task, cursor, cursor + PAGE_SIZE);
        const struct task_address_space_state *mm = sched_task_mm(task);
        uint64_t stack_low = mm->initial_stack_low ? mm->initial_stack_low : task->stack_low;
        uint64_t stack_top = mm->initial_stack_top ? mm->initial_stack_top : task->stack_top;
        uint64_t piece_end;
        if (vma) {
            piece_end = vma->end < end ? vma->end : end;
            if (dump_hint) {
                int rc = madvise_dump_piece(task, cursor, piece_end, vma, behavior == LINUX_MADV_DONTDUMP);
                if (rc) return rc;
            }
            if (behavior == LINUX_MADV_DONTNEED) {
                if (vma->flags & (TASK_VMA_FLAG_LOCKED | TASK_VMA_FLAG_DEVICE |
                                  TASK_VMA_FLAG_VDSO | TASK_VMA_FLAG_VVAR))
                    return -RELIEFOS_EINVAL;
                task_unmap_pages(task, cursor, piece_end);
            }
            if (behavior == LINUX_MADV_FREE) {
                const uint32_t invalid = TASK_VMA_FLAG_LOCKED | TASK_VMA_FLAG_SHARED |
                    TASK_VMA_FLAG_FILE | TASK_VMA_FLAG_DEVICE | TASK_VMA_FLAG_SYSV_SHM |
                    TASK_VMA_FLAG_VDSO | TASK_VMA_FLAG_VVAR;
                if (!(vma->flags & TASK_VMA_FLAG_ANON) || (vma->flags & invalid))
                    return -RELIEFOS_EINVAL;
                int rc = madvise_free_piece(task, cursor, piece_end);
                if (rc) return rc;
            }
        } else if (stack_low && cursor >= stack_low && cursor < stack_top) {
            piece_end = stack_top < end ? stack_top : end;
            for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
                struct task_vma *next = sched_task_vma_at(task, i);
                if (next && next->used && next->start > cursor && next->start < piece_end)
                    piece_end = next->start;
            }
            if (behavior == LINUX_MADV_DONTNEED) task_unmap_pages(task, cursor, piece_end);
            if (behavior == LINUX_MADV_FREE) {
                int rc = madvise_free_piece(task, cursor, piece_end);
                if (rc) return rc;
            }
            if (dump_hint) {
                int rc = madvise_dump_piece(task, cursor, piece_end, NULL, behavior == LINUX_MADV_DONTDUMP);
                if (rc) return rc;
            }
        } else {
            hole = true;
            piece_end = end;
            if (stack_low > cursor && stack_low < piece_end) piece_end = stack_low;
            for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
                struct task_vma *next = sched_task_vma_at(task, i);
                if (next && next->used && next->start > cursor && next->start < piece_end)
                    piece_end = next->start;
            }
        }
        cursor = piece_end;
    }
    return hole ? -RELIEFOS_ENOMEM : 0;
}
