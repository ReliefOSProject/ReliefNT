/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include "../user/memory_internal.h"
#include "internal.h"
#include <linux/futex.h>
#include <reliefnt/memcg.h>
#include <reliefnt/shmem_page.h>

static struct shmem_page *resident_pages, **resident_tail = &resident_pages;
static uint64_t resident_count;

static void unlink_page(struct shmem_page *page)
{
    if (!page->link) return;
    *page->link = page->next;
    if (page->next) page->next->link = page->link;
    else if (page->physical) resident_tail = page->link;
    if (page->physical) --resident_count;
    page->link = NULL;
    page->next = NULL;
}

void swap_shmem_track(struct shmem_page *page)
{
    if (!page->physical) return;
    page->link = resident_tail;
    *resident_tail = page;
    resident_tail = &page->next;
    ++resident_count;
}

void swap_shmem_release(struct shmem_page *page)
{
    unlink_page(page);
    if (page->token) swap_slot_put(page->token);
    else mm_free_page(page->physical);
    *page = (struct shmem_page){0};
}

static int read_page(struct shmem_page *page, bool force)
{
    uint64_t physical = swap_slot_alloc_resident ?
        swap_slot_alloc_resident(page->token, NULL, force) : mm_alloc_page();
    if (!physical) return -ENOMEM;
    int result = swap_slot_submit_read(page->token, physical);
    if (result) {
        mm_free_page(physical);
        return result;
    }
    unlink_page(page);
    swap_slot_put(page->token);
    page->token = 0;
    page->physical = physical;
    swap_shmem_track(page);
    if (page->ops->residency) page->ops->residency(page, true);
    return 0;
}

int swap_shmem_read(struct shmem_page *page)
{
    return read_page(page, false);
}

uint64_t swap_shmem_resident_count(void)
{
    return resident_count;
}

/* The writer excludes new PTE installations. Clear every writable alias and
 * synchronize its TLB before handing the frame to the block provider. On a
 * write error an absent PTE simply faults from the still-resident backing. */
static bool visit_aliases(struct shmem_page *backing, bool unmap,
                         bool (*exclude)(const struct mm_struct *, uint64_t),
                         const struct mm_struct *exclude_mm)
{
    for (uint32_t i = 0;; ++i) {
        struct task_struct *task = sched_task_at(i);
        if (!task) break;
        if (task->kind != TASK_KIND_USER || (task->flags & TASK_FLAG_RESOURCES_RELEASED)) continue;
        struct mm_struct *as = sched_task_as(task);
        for (uint32_t j = 0; j < sched_task_vma_capacity(task); ++j) {
            const struct task_vma *vma = sched_task_vma_at(task, j);
            if (!vma || vma->used != 1) continue;
            uint64_t address, cursor = vma->start;
            while ((address = backing->ops->alias(backing, task, vma, cursor))) {
                cursor = address + PAGE_SIZE;
                if (address_space_user_page_phys(as, address) != backing->physical) continue;
                if (unmap) task_unmap_pages(task, address, cursor);
                else if ((exclude_mm && as->cr3 == exclude_mm->cr3) ||
                         (exclude && exclude(as, address)) || (vma->flags & TASK_VMA_FLAG_LOCKED) ||
                         mm_context_lock_intent_intersects(as, address, cursor)) return false;
            }
        }
    }
    return true;
}

int swap_shmem_reclaim(bool (*exclude)(const struct mm_struct *, uint64_t),
                       const struct mm_struct *exclude_mm, const struct cgroup *group)
{
    struct shmem_page *page = resident_pages;
    if (!page) return 0;
    unlink_page(page);
    swap_shmem_track(page);
    uint64_t physical = page->physical;
    if (!mm_page_charged_to(physical, group) ||
        (page->ops->locked && page->ops->locked(page)) || futex_swap_pinned(physical)) return 0;
    if (mm_page_refcount(physical) != 1 && !visit_aliases(page, false, exclude, exclude_mm)) return 0;
    uint64_t token;
    int result = swap_slot_alloc_page(physical, &token);
    if (result) return result == -EDQUOT ? 0 : result;
    struct swap_area *area = swap_area_for_token(token);
    if (!area) {
        swap_slot_put(token);
        return -EIO;
    }
    page->evicted = true;
    if (mm_page_refcount(physical) != 1) {
        (void)visit_aliases(page, true, NULL, NULL);
        if (mm_page_refcount(physical) != 1) {
            swap_slot_put(token);
            return 0;
        }
    }
    result = swap_slot_submit_write(token, physical);
    if (result) {
        swap_slot_put(token);
        return result;
    }
    unlink_page(page);
    page->physical = 0;
    page->token = token;
    page->link = &area->shared_pages;
    page->next = area->shared_pages;
    if (page->next) page->next->link = &page->next;
    area->shared_pages = page;
    if (page->ops->residency) page->ops->residency(page, false);
    return mm_free_page_reclaimed(physical) ? 1 : 0;
}

int swap_shmem_drain(struct swap_area *area)
{
    if (!area->shared_pages) return 0;
    int result = read_page(area->shared_pages, true);
    return result ? result : 1;
}

static struct shmem_page *lookup_page(struct task_struct *task, const struct task_vma *vma, uint64_t page)
{
    if (vma->flags & TASK_VMA_FLAG_SYSV_SHM) return sysv_shm_backing_page(vma, page);
    if ((vma->flags & (TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_SHARED)) ==
        (TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_SHARED))
        return mm_shared_backing_page(sched_task_as(task), page);
    if ((vma->flags & TASK_VMA_FLAG_FILE) && (vma->file_node.flags & STORAGE_NODE_FLAG_TMPFS) &&
        storage_tmpfs_shmem_page)
        return storage_tmpfs_shmem_page(&vma->file_node, vma->file_offset + page - vma->start);
    return NULL;
}

int swap_shmem_fault(struct task_struct *task, uint64_t page, uint64_t error, bool prefault)
{
    struct task_vma *vma = task_vma_containing(task, page, page + PAGE_SIZE);
    if (!vma) return 0;
    struct shmem_page *backing = lookup_page(task, vma, page);
    if (!backing || !(prefault ? backing->evicted : backing->token != 0)) return 0;
    if (vma->prot == LINUX_PROT_NONE || ((error & 2) && !(vma->prot & LINUX_PROT_WRITE)) ||
        ((error & 16) && !(vma->prot & LINUX_PROT_EXEC)) || (error & 8)) return -EACCES;
    if (!kernel_execution_is_outermost()) return -EDEADLK;
    int result = shmem_page_restore(backing);
    if (result) return result;
    uint64_t flags = vma->prot & LINUX_PROT_EXEC ? 0 : RELIEFNT_PAGE_NOEXEC;
    bool shared = (vma->flags & TASK_VMA_FLAG_SHARED) != 0;
    if (shared) flags |= RELIEFNT_PAGE_SHARED;
    if (vma->prot & LINUX_PROT_WRITE) flags |= shared ? RELIEFNT_PAGE_WRITABLE : RELIEFNT_PAGE_COW;
    struct mm_struct *as = sched_task_as(task);
    mm_retain_page(backing->physical);
    if (!address_space_map_user_page(as, page, backing->physical, flags)) {
        mm_free_page(backing->physical);
        return -ENOMEM;
    }
    if ((error & 2) && !shared && !address_space_handle_cow_fault(as, page)) return -ENOMEM;
    return 1;
}
