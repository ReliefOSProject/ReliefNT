/* Native LP64 SysV SHM. Registry pages, PTE refs, and VMA identities are
 * separate ownerships. The superseded draft remains in task-19-before-*.
 */
#include <reliefnt/sysv_shm.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/swap.h>
#include <reliefnt/sched.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/memcg.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/shmem_page.h>
#include <reliefnt/time.h>
#include <reliefnt/usercopy.h>
#include <linux/shm.h>
#include <linux/capability.h>
#include <linux/mman.h>
#include <limits.h>
#include "sysv_permissions.h"
#include "sysv_ids.h"

#define SYSV_SHM_SLOTS 4096u
#define SYSV_SHM_PAGE 4096ULL
#define SYSV_SHM_MAX_PAGES 65536u
#define SYSV_SHM_MAX_BYTES (SYSV_SHM_MAX_PAGES * SYSV_SHM_PAGE)
#define SYSV_SHM_DEST 01000u
#define SYSV_SHM_LOCKED 02000u

extern void tmpfs_account_pages(int delta) __attribute__((weak));

struct sysv_shm_segment {
    struct shmid64_ds stat;
    struct sysv_shm_state *state;
    struct sysv_shm_segment *lock_next, **lock_link;
    struct shmem_page **pages;
    uint32_t resident, swapped;
    uint32_t page_count, locked_uid, pending_attach;
    int32_t id;
    bool deleted;
};
struct sysv_shm_attachment {
    struct sysv_shm_segment *segment;
    struct ipc_namespace *ns;
    uint64_t base, identity, fork_origin;
    uint32_t pieces;
};
static struct sysv_shm_state initial_shared_memory;
static struct sysv_shm_segment *locked_segments;
static uint64_t sysv_shm_identity;

static struct sysv_shm_state *sysv_shm_state(const struct task_struct *task)
{
    return task->nsproxy->ipc_ns ? task->nsproxy->ipc_ns->shared_memory : &initial_shared_memory;
}

/** @brief Prepare one fixed shmctl operand before its copy or mutation.
 * @param task Caller under the outer execution writer. @param address User VA.
 * @param size Exact operand length. @param writing True for output.
 * @return Zero, EFAULT or private prerequisite contention, with no retained VA.
 */
static int sysv_shm_prepare(struct task_struct *task,uint64_t address,uint64_t size,bool writing)
{
    int rc=swap_prepare_user_range(task,address,size,writing);
    if(rc==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
    return rc<0 ? -LINUX_EFAULT : 0;
}

/** @brief Read the realtime clock for IPC metadata. @return Seconds. */
static long sysv_shm_now(void)
{
    struct linux_timespec now = {0};
    (void)time_clock_get(LINUX_CLOCK_REALTIME, &now);
    return (long)now.tv_sec;
}
/** @brief Check effective and supplementary group membership.
 * @param task Caller credentials. @param gid Segment owner or creator group.
 * @return True when the caller belongs to that group.
 */
static bool sysv_shm_group(const struct task_struct *task, uint32_t gid)
{
    if (task->fsgid == gid) return true;
    if (task->groups) for (int i = 0; i < task->groups->ngroups; ++i)
        if (task->groups->gid[i].val == gid) return true;
    return false;
}
/** @brief Apply owner/group/other DAC and CAP_IPC_OWNER.
 * @param task Caller credentials. @param segment Live registry entry.
 * @param requested Linux permission bits, collapsed into read/write/execute.
 * @return True when DAC or the effective capability permits access.
 * The override is checked in the IPC namespace's owning user namespace.
 */
static bool sysv_shm_access(const struct task_struct *task,
                            const struct sysv_shm_segment *segment, uint32_t requested)
{
    const struct ipc64_perm *perm = &segment->stat.shm_perm;
    uint32_t mode = perm->mode;
    requested = (requested | (requested >> 3) | (requested >> 6)) & 7;
    if (task->euid == perm->uid || task->euid == perm->cuid) mode >>= 6;
    else if (sysv_shm_group(task, perm->gid) || sysv_shm_group(task, perm->cgid)) mode >>= 3;
    return !(requested & ~mode) ||
        task_ns_capable(task, ipc_namespace_owner(task->nsproxy->ipc_ns), CAP_IPC_OWNER);
}
/** @brief Check IPC_SET/RMID ownership.
 * @param task Caller credentials. @param segment Live registry entry.
 * @return True for its owner, creator, or CAP_SYS_ADMIN.
 * The override is checked in the IPC namespace's owning user namespace.
 */
static bool sysv_shm_owner(const struct task_struct *task, const struct sysv_shm_segment *segment)
{
    return task->euid == segment->stat.shm_perm.uid || task->euid == segment->stat.shm_perm.cuid ||
        task_ns_capable(task, ipc_namespace_owner(task->nsproxy->ipc_ns), CAP_SYS_ADMIN);
}
/** @brief Resolve a generation ID or SHM_STAT slot.
 * @param id Nonnegative native ID or slot. @param index Select a slot lookup.
 * @return Borrowed live entry, including one marked RMID, or NULL.
 */
static struct sysv_shm_segment *sysv_shm_find(const struct sysv_shm_state *state,
                                            int32_t id, bool index)
{
    if (id < 0 || (index && (uint32_t)id >= IPC_ID_SLOTS)) return NULL;
    struct sysv_shm_segment *s = ipc_id_get(&state->ids, (uint32_t)id & IPC_ID_MASK);
    return s && (index || s->id == id) ? s : NULL;
}

/** @brief Remove a segment from the user memlock ledger exactly once. */
static void sysv_shm_unlock(struct sysv_shm_segment *s)
{
    if (!s->lock_link) return;
    *s->lock_link = s->lock_next;
    if (s->lock_next) s->lock_next->lock_link = s->lock_link;
    s->lock_link = NULL;
    s->lock_next = NULL;
    s->stat.shm_perm.mode &= ~SYSV_SHM_LOCKED;
}

/** @brief Stop resolving IDs to the segment while retaining all attached pages. */
static void sysv_shm_unpublish(struct sysv_shm_segment *s)
{
    if (!s->state) return;
    ipc_id_remove(&s->state->ids, (uint32_t)s->id & IPC_ID_MASK);
    s->state->pages -= s->page_count;
    s->state = NULL;
}
/** @brief Release registry-owned page references and the retired segment.
 * @param segment Unattached entry with no pending attach operation.
 * @return No value; page table references retain their own backing ownership.
 */
static void sysv_shm_destroy(struct sysv_shm_segment *segment)
{
    sysv_shm_unpublish(segment);
    sysv_shm_unlock(segment);
    for (uint32_t i = 0; i < segment->page_count; ++i) {
        struct shmem_page *page = segment->pages[i];
        if (!page) continue;
        if (page->physical && tmpfs_account_pages) tmpfs_account_pages(-1);
        shmem_page_release(page);
        kernel_free(page);
    }
    kernel_free(segment->pages);
    kernel_free(segment);
}
void sysv_shm_namespace_clear(struct sysv_shm_state *state)
{
    uint32_t cursor = 0;
    struct sysv_shm_segment *s;
    while ((s = ipc_id_next(&state->ids, &cursor))) {
        sysv_shm_unpublish(s);
        s->deleted = true;
        if (!s->stat.shm_nattch && !s->pending_attach) sysv_shm_destroy(s);
    }
}
/** @brief Create or find a key. Data pages are allocated on first access.
 * @param task Caller and segment creator. @param key Native IPC key.
 * @param size Logical byte count. @param flags IPC creation and permission bits.
 * @return Generation-bearing ID or negative errno; failures publish no entry.
 */
static int64_t sysv_shm_get(struct task_struct *task, int32_t key, uint64_t size, uint32_t flags)
{
    struct sysv_shm_state *state = sysv_shm_state(task);
    if (key != IPC_PRIVATE) {
        uint32_t cursor = 0;
        struct sysv_shm_segment *s;
        while ((s = ipc_id_next(&state->ids, &cursor))) {
            if (s->deleted || s->stat.shm_perm.key != key) continue;
            if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) return -LINUX_EEXIST;
            if (size > s->stat.shm_segsz) return -LINUX_EINVAL;
            return sysv_shm_access(task, s, flags & 0777) ? s->id : -LINUX_EACCES;
        }
        if (!(flags & IPC_CREAT)) return -LINUX_ENOENT;
    }
    if (!size || size > SYSV_SHM_MAX_BYTES) return -LINUX_EINVAL;
    if (flags & SHM_HUGETLB) return -LINUX_ENOSYS;
    uint32_t count = (uint32_t)((size + SYSV_SHM_PAGE - 1) / SYSV_SHM_PAGE);
    if (state->ids.count >= SYSV_SHM_SLOTS || count > SYSV_SHM_MAX_PAGES - state->pages)
        return -LINUX_ENOSPC;
    struct sysv_shm_segment *s = kernel_malloc(sizeof(*s));
    if (!s) return -LINUX_ENOMEM;
    *s = (struct sysv_shm_segment){0};
    s->pages = kernel_malloc((uint64_t)count * sizeof(*s->pages));
    if (!s->pages) { kernel_free(s); return -LINUX_ENOMEM; }
    __builtin_memset(s->pages, 0, (uint64_t)count * sizeof(*s->pages));
    s->page_count = count;
    int32_t id = ipc_id_add(&state->ids, s);
    if (id < 0) {
        sysv_shm_destroy(s);
        return id;
    }
    s->id = id;
    s->state = state;
    s->stat.shm_perm = (struct ipc64_perm){.key = key, .uid = task->euid, .gid = task->egid,
        .cuid = task->euid, .cgid = task->egid, .mode = flags & 0777,
        .seq = (unsigned short)state->ids.sequence};
    s->stat.shm_segsz = size; s->stat.shm_ctime = sysv_shm_now();
    s->stat.shm_cpid = (int)sched_task_tgid(task);
    state->pages += count;
    return s->id;
}
/** @brief Attach a segment, including an RMID entry held by existing VMAs.
 * @param task Current user address space. @param id Native segment ID.
 * @param address Requested address or zero. @param flags Native SHM attach flags.
 * @return User address or negative errno, with no new attachment on failure.
 */
static int64_t sysv_shm_attach(struct task_struct *task, int32_t id, uint64_t address, uint32_t flags)
{
    if (id < 0) return -LINUX_EINVAL;
    if (address & (SYSV_SHM_PAGE - 1)) {
        if (flags & SHM_RND) address &= ~(SYSV_SHM_PAGE - 1);
        else return -LINUX_EINVAL;
    }
    if (!address && (flags & SHM_REMAP)) return -LINUX_EINVAL;
    struct sysv_shm_segment *s = sysv_shm_find(sysv_shm_state(task), id, false);
    if (!s) return -LINUX_EINVAL;
    uint32_t requested = flags & SHM_RDONLY ? 4 : 6;
    if (flags & SHM_EXEC) requested |= 1;
    if (!sysv_shm_access(task, s, requested)) return -LINUX_EACCES;
    uint32_t prot = LINUX_PROT_READ | (flags & SHM_RDONLY ? 0 : LINUX_PROT_WRITE);
    if (flags & SHM_EXEC) prot |= LINUX_PROT_EXEC;
    if ((prot & (LINUX_PROT_WRITE | LINUX_PROT_EXEC)) ==
        (LINUX_PROT_WRITE | LINUX_PROT_EXEC)) return -LINUX_EACCES;
    struct sysv_shm_attachment *a = kernel_malloc(sizeof(*a));
    if (!a) return -LINUX_ENOMEM;
    *a = (struct sysv_shm_attachment){.segment = s, .identity = ++sysv_shm_identity, .pieces = 1};
    ++s->pending_attach;
    int64_t mapped = syscall_mm_map_sysv_shm(task, address,
        (uint64_t)s->page_count * SYSV_SHM_PAGE, prot, prot | LINUX_PROT_EXEC,
        (flags & SHM_REMAP) != 0, a, s->pages);
    --s->pending_attach;
    if (mapped < 0) {
        kernel_free(a);
        if (s->deleted && !s->stat.shm_nattch && !s->pending_attach) sysv_shm_destroy(s);
        return mapped == SWAP_STORAGE_CONTENDED ? KERNEL_SYSCALL_SWAP_CONTENDED : mapped;
    }
    a->ns = get_ipc_ns(task->nsproxy->ipc_ns);
    a->base = (uint64_t)mapped; ++s->stat.shm_nattch;
    s->stat.shm_atime = sysv_shm_now(); s->stat.shm_lpid = (int)sched_task_tgid(task);
    return mapped;
}
/** @brief Retain a split VMA piece and reflect native nattch behavior.
 * @param vma Newly copied piece whose attachment identity is already assigned.
 * @return No value; non-SHM VMAs are ignored.
 */
void sysv_shm_vma_split(struct task_vma *vma)
{
    if (!vma || !vma->sysv_shm_attachment) return;
    ++vma->sysv_shm_attachment->pieces;
    ++vma->sysv_shm_attachment->segment->stat.shm_nattch;
}
/** @brief Clone an attachment into a new MM, grouping its split pieces.
 * @param child New address space whose copied metadata is being initialized.
 * @param dst Destination VMA, without an owned attachment reference yet.
 * @param src Parent VMA with a live attachment.
 * @return Zero or -ENOMEM; failed destination owns no SHM reference.
 */
int sysv_shm_vma_clone(struct task_struct *child, struct task_vma *dst, const struct task_vma *src)
{
    dst->sysv_shm_attachment = NULL;
    struct sysv_shm_attachment *source = src->sysv_shm_attachment;
    if (!source) return 0;
    for (uint32_t i = 0; i < sched_task_vma_capacity(child); ++i) {
        struct task_vma *v = sched_task_vma_at(child, i);
        if (!v || v == dst || !v->sysv_shm_attachment ||
            v->sysv_shm_attachment->fork_origin != source->identity) continue;
        dst->sysv_shm_attachment = v->sysv_shm_attachment; sysv_shm_vma_split(dst); return 0;
    }
    struct sysv_shm_attachment *a = kernel_malloc(sizeof(*a));
    if (!a) return -LINUX_ENOMEM;
    *a = (struct sysv_shm_attachment){.segment = source->segment, .base = source->base,
        .ns = get_ipc_ns(source->ns), .identity = ++sysv_shm_identity,
        .fork_origin = source->identity, .pieces = 1};
    dst->sysv_shm_attachment = a; ++a->segment->stat.shm_nattch;
    a->segment->stat.shm_atime = sysv_shm_now(); a->segment->stat.shm_lpid = (int)sched_task_tgid(child);
    return 0;
}
/** @brief Release one VMA piece and destroy an RMID segment after last detach.
 * @param task Detaching process used for lpid, or NULL when unavailable.
 * @param vma Owned VMA piece whose attachment pointer is cleared.
 * @return No value; registry references are retired only after the last piece.
 */
void sysv_shm_vma_release(struct task_struct *task, struct task_vma *vma)
{
    if (!vma || !vma->sysv_shm_attachment) return;
    struct sysv_shm_attachment *a = vma->sysv_shm_attachment;
    struct sysv_shm_segment *s = a->segment; vma->sysv_shm_attachment = NULL;
    if (s->stat.shm_nattch) --s->stat.shm_nattch;
    s->stat.shm_dtime = sysv_shm_now(); if (task) s->stat.shm_lpid = (int)sched_task_tgid(task);
    bool last_piece = a->pieces && !--a->pieces;
    if (s->deleted && !s->stat.shm_nattch && !s->pending_attach) sysv_shm_destroy(s);
    if (last_piece) {
        put_ipc_ns(a->ns);
        kernel_free(a);
    }
}

static struct sysv_shm_attachment *sysv_shm_page_attachment(const struct task_vma *vma,
                                                           uint64_t page, uint64_t *index)
{
    struct sysv_shm_attachment *a = vma ? vma->sysv_shm_attachment : NULL;
    if (!a || page < a->base || page < vma->start || page >= vma->end) return NULL;
    *index = (page - a->base) / SYSV_SHM_PAGE;
    return *index < a->segment->page_count ? a : NULL;
}

struct shmem_page *sysv_shm_backing_page(const struct task_vma *vma, uint64_t page)
{
    uint64_t index;
    struct sysv_shm_attachment *a = sysv_shm_page_attachment(vma, page, &index);
    return a ? a->segment->pages[index] : NULL;
}

#ifdef CONFIG_SWAP
static uint64_t sysv_shm_swap_alias(const struct shmem_page *page, struct task_struct *task,
                                    const struct task_vma *vma, uint64_t start)
{
    (void)task;
    const struct sysv_shm_attachment *a = vma->sysv_shm_attachment;
    if (!a || a->segment != page->owner) return 0;
    uint64_t address = a->base + page->offset;
    return address >= start && address < vma->end ? address : 0;
}

static bool sysv_shm_swap_locked(const struct shmem_page *page)
{
    const struct sysv_shm_segment *s = page->owner;
    return (s->stat.shm_perm.mode & SYSV_SHM_LOCKED) != 0;
}

static void sysv_shm_swap_residency(struct shmem_page *page, bool resident)
{
    struct sysv_shm_segment *s = page->owner;
    if (resident) { ++s->resident; --s->swapped; }
    else { --s->resident; ++s->swapped; }
    if (tmpfs_account_pages) tmpfs_account_pages(resident ? 1 : -1);
}

static const struct shmem_page_ops sysv_shm_swap_ops = {
    .alias = sysv_shm_swap_alias, .locked = sysv_shm_swap_locked, .residency = sysv_shm_swap_residency,
};
#else
static const struct shmem_page_ops sysv_shm_swap_ops = {0};
#endif

static int sysv_shm_get_page(struct sysv_shm_segment *s, uint64_t index)
{
    struct shmem_page *page = s->pages[index];
    if (page) return shmem_page_restore(page);
    page = kernel_malloc(sizeof(*page));
    if (!page) return -LINUX_ENOMEM;
    uint64_t physical = mm_alloc_accounted_page(NULL, MEMCG_SHMEM);
    void *data = physical ? mm_phys_to_virt(physical) : NULL;
    if (!data) {
        if (physical) mm_free_page(physical);
        kernel_free(page);
        return -LINUX_ENOMEM;
    }
    __builtin_memset(data, 0, SYSV_SHM_PAGE);
    shmem_page_init(page, physical, s, index * SYSV_SHM_PAGE, &sysv_shm_swap_ops);
    s->pages[index] = page;
    ++s->resident;
    if (tmpfs_account_pages) tmpfs_account_pages(1);
    return 0;
}

int sysv_shm_populate_locked(struct sysv_shm_attachment *a)
{
    for (uint32_t i = 0; i < a->segment->page_count; ++i) {
        int result = sysv_shm_get_page(a->segment, i);
        if (result) return result;
    }
    return 0;
}

/** @brief Restore one attachment leaf from its segment-owned page.
 * @param task Execution-owned address space. @param vma Retained attachment VMA.
 * @param page Aligned virtual address inside the original attachment.
 * @return Zero or negative EFAULT/ENOMEM; successful mapping owns a PMM pin.
 */
int sysv_shm_fault_page(struct task_struct *task, struct task_vma *vma, uint64_t page)
{
    uint64_t index;
    struct sysv_shm_attachment *a = sysv_shm_page_attachment(vma, page, &index);
    if (!task || !a) return -LINUX_EFAULT;
    int result = sysv_shm_get_page(a->segment, index);
    if (result) return result;
    uint64_t phys = a->segment->pages[index]->physical;
    uint64_t flags = RELIEFNT_PAGE_SHARED;
    if (vma->prot & LINUX_PROT_WRITE) flags |= RELIEFNT_PAGE_WRITABLE;
    if (!(vma->prot & LINUX_PROT_EXEC)) flags |= RELIEFNT_PAGE_NOEXEC;
    mm_retain_page(phys);
    if (!address_space_map_user_page(sched_task_as(task), page, phys, flags)) {
        mm_free_page(phys);
        return -LINUX_ENOMEM;
    }
    return 0;
}
/** @brief Check attachment backing without acquiring a mapping reference.
 * @param vma Live attachment VMA. @param page Aligned address in that piece.
 * @return True when its segment owns the corresponding page.
 */
bool sysv_shm_page_resident(struct task_vma *vma, uint64_t page)
{
    struct shmem_page *backing = sysv_shm_backing_page(vma, page);
    return backing && backing->physical;
}
/** @brief Detach all remaining split pieces for one original shmat address.
 * @param task Current user address space. @param address Original shmat base.
 * @return Zero or negative errno; unrelated and adjacent VMAs stay live.
 */
static int64_t sysv_shm_detach(struct task_struct *task, uint64_t address)
{
    if (!address || (address & (SYSV_SHM_PAGE - 1))) return -LINUX_EINVAL;
    struct sysv_shm_attachment *a = NULL;
    uint64_t first = UINT64_MAX;
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *v = sched_task_vma_at(task, i);
        /* VMA slots are unordered. A remapped prefix may share its original
         * base with an older attachment's tail: Linux selects the first VMA
         * in address order, not the first metadata slot. */
        if (v && v->used && v->sysv_shm_attachment &&
            v->sysv_shm_attachment->base == address && v->start < first) {
            a = v->sysv_shm_attachment;
            first = v->start;
        }
    }
    if (!a) return -LINUX_EINVAL;
    for (;;) {
        struct task_vma *piece = NULL;
        for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
            struct task_vma *v = sched_task_vma_at(task, i);
            if (v && v->used && v->sysv_shm_attachment == a) { piece = v; break; }
        }
        if (!piece) return 0;
        bool last = a->pieces == 1;
        int ret = (int)syscall_mm_munmap(piece->start, piece->end - piece->start);
        if (ret) return ret;
        if (last) return 0;
    }
}
/** @brief Lock or unlock resident pages under owner and memlock policy.
 * @param task Caller credentials and shared resource limits.
 * @param s Live segment. @param lock True for SHM_LOCK, false for SHM_UNLOCK.
 * @return Zero or negative errno, without changing a denied segment's mode.
 * The memlock override is checked in the initial user namespace.
 */
static int sysv_shm_lock(struct task_struct *task, struct sysv_shm_segment *s, bool lock)
{
    bool privileged = task_ns_capable(task, ipc_namespace_owner(task->nsproxy->ipc_ns), CAP_IPC_LOCK);
    if (!privileged && task->euid != s->stat.shm_perm.uid &&
        task->euid != s->stat.shm_perm.cuid) return -LINUX_EPERM;
    uint64_t limit = sched_task_limits(task)->memlock.rlim_cur;
    if (!privileged && lock && !limit) return -LINUX_EPERM;
    if (lock && !(s->stat.shm_perm.mode & SYSV_SHM_LOCKED)) {
        uint64_t held = 0, bytes = (uint64_t)s->page_count * SYSV_SHM_PAGE;
        for (struct sysv_shm_segment *o = locked_segments; o; o = o->lock_next) {
            if (o->locked_uid == task->uid)
                held += (uint64_t)o->page_count * SYSV_SHM_PAGE;
        }
        if (!(task_initial_capabilities(task) & (1ULL << CAP_IPC_LOCK)) &&
            (bytes > limit || held > limit - bytes)) return -LINUX_ENOMEM;
        s->locked_uid = task->uid;
        s->stat.shm_perm.mode |= SYSV_SHM_LOCKED;
        s->lock_link = &locked_segments;
        s->lock_next = locked_segments;
        if (locked_segments) locked_segments->lock_link = &s->lock_next;
        locked_segments = s;
    } else if (!lock) sysv_shm_unlock(s);
    return 0;
}
/** @brief Dispatch LP64 shmctl with namespace-local identity input/output.
 * @param task Caller credentials and output address space.
 * @param id Native ID or SHM_STAT slot. @param command Native unmodified command.
 * @param pointer User structure address, ignored for RMID and LOCK/UNLOCK.
 * @return Native command result or negative errno.
 */
static int64_t sysv_shm_control(struct task_struct *task, int32_t id, int32_t command, uint64_t pointer)
{
    struct sysv_shm_state *state = sysv_shm_state(task);
    if (id < 0 || command < 0) return -LINUX_EINVAL;
    if (command == IPC_INFO) {
        struct shminfo64 info = {.shmmax = SYSV_SHM_MAX_BYTES, .shmmin = 1,
            .shmmni = SYSV_SHM_SLOTS, .shmseg = SYSV_SHM_SLOTS,
            .shmall = SYSV_SHM_MAX_PAGES};
        int prep=sysv_shm_prepare(task,pointer,sizeof(info),true);if(prep)return prep;
        return user_copy_to_task(task, pointer, &info, sizeof(info)) ?
            -LINUX_EFAULT : ipc_id_max(&state->ids);
    }
    if (command == SHM_INFO) {
        struct shm_info info = {.used_ids = (int)state->ids.count,
            .shm_tot = state->pages};
        uint32_t cursor = 0;
        struct sysv_shm_segment *segment;
        while ((segment = ipc_id_next(&state->ids, &cursor))) {
            info.shm_rss += segment->resident;
            info.shm_swp += segment->swapped;
        }
        int prep=sysv_shm_prepare(task,pointer,sizeof(info),true);if(prep)return prep;
        return user_copy_to_task(task, pointer, &info, sizeof(info)) ?
            -LINUX_EFAULT : ipc_id_max(&state->ids);
    }
    bool stat = command == IPC_STAT || command == SHM_STAT || command == SHM_STAT_ANY;
    struct shmid64_ds input;
    if (!stat && command != IPC_SET && command != IPC_RMID &&
        command != SHM_LOCK && command != SHM_UNLOCK) return -LINUX_EINVAL;
    if (command == IPC_SET) {
        int prep=sysv_shm_prepare(task,pointer,sizeof(input),false);if(prep)return prep;
        if (!user_range_ok(pointer, sizeof(input))) return -LINUX_EFAULT;
        __builtin_memcpy(&input, (const void *)(uintptr_t)pointer, sizeof(input));
    }
    struct sysv_shm_segment *s = sysv_shm_find(state, id,
        command == SHM_STAT || command == SHM_STAT_ANY);
    if (!s) return -LINUX_EINVAL;
    if (command == IPC_RMID || command == IPC_SET) {
        if (!sysv_shm_owner(task, s)) return -LINUX_EPERM;
        if (command == IPC_RMID) {
            s->deleted = true;
            s->stat.shm_perm.key = IPC_PRIVATE;
            s->stat.shm_perm.mode |= SYSV_SHM_DEST;
            if (!s->stat.shm_nattch && !s->pending_attach) sysv_shm_destroy(s);
        } else {
            int error = sysv_permissions_update(task, &input.shm_perm, &s->stat.shm_perm);
            if (error) return error;
            s->stat.shm_ctime = sysv_shm_now();
        }
        return 0;
    }
    if (command == SHM_LOCK || command == SHM_UNLOCK)
        return sysv_shm_lock(task, s, command == SHM_LOCK);
    if (command != SHM_STAT_ANY && !sysv_shm_access(task, s, 4)) return -LINUX_EACCES;
    int prep=sysv_shm_prepare(task,pointer,sizeof(s->stat),true);if(prep)return prep;
    struct shmid64_ds output = s->stat;
    sysv_permissions_to_user(task, &output.shm_perm);
    return user_copy_to_task(task, pointer, &output, sizeof(output)) ?
        -LINUX_EFAULT : (command == IPC_STAT ? 0 : s->id);
}
/** @brief Execute native shmget/shmat/shmdt/shmctl; no private SHM fallback.
 * @param number Canonical x86_64 syscall number.
 * @param a0 First native argument. @param a1 Second native argument.
 * @param a2 Third native argument.
 * @return Native result or negative errno; unknown syscall numbers return ENOSYS.
 */
int64_t syscall_sysv_shm(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2)
{
    struct task_struct *task = sched_current_task(); if (!task) return -LINUX_ESRCH;
    switch (number) {
    case __NR_shmget: return sysv_shm_get(task, (int32_t)a0, a1, (uint32_t)a2);
    case __NR_shmat: return sysv_shm_attach(task, (int32_t)a0, a1, (uint32_t)a2);
    case __NR_shmdt: return sysv_shm_detach(task, a0);
    case __NR_shmctl: return sysv_shm_control(task, (int32_t)a0, (int32_t)a1, a2);
    default: return -LINUX_ENOSYS;
    }
}
