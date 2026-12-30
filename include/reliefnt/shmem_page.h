/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SHMEM_PAGE_H
#define RELIEFNT_SHMEM_PAGE_H

#include <reliefnt/mm.h>
#include <linux/errno.h>

struct mm_struct;
struct cgroup;
struct task_struct;
struct task_vma;
struct shmem_page;
struct swap_area;
struct storage_node;
struct tmpfs_super;

struct shmem_page_ops {
    /* Return the first alias at or after start in this VMA, or zero. */
    uint64_t (*alias)(const struct shmem_page *page, struct task_struct *task,
                      const struct task_vma *vma, uint64_t start);
    bool (*locked)(const struct shmem_page *page);
    void (*residency)(struct shmem_page *page, bool resident);
};

struct shmem_page {
    uint64_t physical;
#ifdef CONFIG_SWAP
    uint64_t token, offset;
    void *owner;
    const struct shmem_page_ops *ops;
    struct shmem_page *next, **link;
    bool evicted;
#endif
};

#ifdef CONFIG_SWAP
void swap_shmem_track(struct shmem_page *page) __attribute__((weak));
void swap_shmem_release(struct shmem_page *page) __attribute__((weak));
int swap_shmem_read(struct shmem_page *page) __attribute__((weak));
uint64_t swap_shmem_resident_count(void) __attribute__((weak));
int swap_shmem_reclaim(bool (*exclude)(const struct mm_struct *, uint64_t),
                       const struct mm_struct *exclude_mm, const struct cgroup *group) __attribute__((weak));
int swap_shmem_drain(struct swap_area *area) __attribute__((weak));
int swap_shmem_fault(struct task_struct *task, uint64_t page, uint64_t error, bool prefault)
    __attribute__((weak));
struct shmem_page *tmpfs_shmem_page(struct tmpfs_super *fs, uint32_t ino, uint64_t offset);
struct shmem_page *storage_tmpfs_shmem_page(const struct storage_node *node, uint64_t offset)
    __attribute__((weak));
#endif
struct shmem_page *mm_shared_backing_page(struct mm_struct *as, uint64_t page);

/* The backing owns one PMM reference or one swap-slot reference. The
 * execution writer serializes changes to the page, aliases and swap lists. */
static inline void shmem_page_init(struct shmem_page *page, uint64_t physical, void *owner,
                                  uint64_t offset, const struct shmem_page_ops *ops)
{
    *page = (struct shmem_page){.physical = physical};
#ifdef CONFIG_SWAP
    page->owner = owner;
    page->offset = offset;
    page->ops = ops;
    if (swap_shmem_track) swap_shmem_track(page);
#else
    (void)owner;
    (void)offset;
    (void)ops;
#endif
}

static inline void shmem_page_release(struct shmem_page *page)
{
#ifdef CONFIG_SWAP
    if (swap_shmem_release) {
        swap_shmem_release(page);
        return;
    }
#endif
    mm_free_page(page->physical);
}

static inline int shmem_page_restore(struct shmem_page *page)
{
    if (page->physical) return 0;
#ifdef CONFIG_SWAP
    if (page->token && swap_shmem_read) return swap_shmem_read(page);
#endif
    return -EIO;
}

#endif
