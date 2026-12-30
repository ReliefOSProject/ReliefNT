#include "memory_internal.h"
#include <reliefnt/exec_file.h>

/**
 * Task vma attrs match.
 * @param vma Value supplied by the caller.
 * @param prot Value supplied by the caller.
 * @param flags Identifier or flags controlling the operation.
 * @return The value or status produced by the operation.
 */
static int task_vma_attrs_match(const struct task_vma *vma, uint64_t prot, uint32_t flags);

/**
 * Storage nodes equal.
 * @param a Value supplied by the caller.
 * @param b Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static int storage_nodes_equal(const struct storage_node *a, const struct storage_node *b);

/**
 * Task vma file attrs match.
 * @param vma Value supplied by the caller.
 * @param file_node Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static int task_vma_file_attrs_match(const struct task_vma *vma,
                                     const struct storage_node *file_node);

/**
 * Task vma left adjacent.
 * @param task Value supplied by the caller.
 * @param start Value supplied by the caller.
 * @param prot Value supplied by the caller.
 * @param flags Identifier or flags controlling the operation.
 * @param file_node Value supplied by the caller.
 * @param file_offset Offset of the first mapped file byte.
 * @param max_prot Maximum protection authorized by the source description.
 * @param mapping_file Source OFD for mmap, NULL for anonymous/ELF metadata;
 *        adjacent mappings coalesce only when this OFD identity also matches.
 * @return The value or status produced by the operation.
 */
static struct task_vma *task_vma_left_adjacent(struct task_struct *task, uint64_t start,
                                                uint64_t prot, uint32_t flags,
                                                const struct storage_node *file_node,
                                                uint64_t file_offset, uint32_t max_prot,
                                       struct task_file *mapping_file);

/**
 * Task vma right adjacent.
 * @param task Value supplied by the caller.
 * @param end Value supplied by the caller.
 * @param prot Value supplied by the caller.
 * @param flags Identifier or flags controlling the operation.
 * @param file_node Value supplied by the caller.
 * @param file_offset Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
static struct task_vma *task_vma_right_adjacent(struct task_struct *task, uint64_t end,
                                                 uint64_t prot, uint32_t flags,
                                                 const struct storage_node *file_node,
                                                 uint64_t file_offset,
                                                 uint64_t len, uint32_t max_prot,
                                       struct task_file *mapping_file);


/**
 * Task vma free slot.
 * @param task Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
struct task_vma *task_vma_free_slot(struct task_struct *task)
{
    if (!task) {
        return NULL;
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (vma && !vma->used) {
            return vma;
        }
    }
    return sched_task_vma_at(task, sched_task_vma_capacity(task));
}

/**
 * Find a free VMA slot without retaining a pointer across metadata growth.
 * @param task User task whose VMA store is searched.
 * @param index_out Receives the stable VMA slot index.
 * @return Zero on success or a negative errno when the store cannot grow.
 */
int task_vma_free_slot_index(struct task_struct *task, uint32_t *index_out)
{
    if (!task || !index_out) return -RELIEFOS_EINVAL;
    uint32_t capacity = sched_task_vma_capacity(task);
    for (uint32_t i = 0; i < capacity; ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (vma && !vma->used) {
            *index_out = i;
            return 0;
        }
    }
    if (!sched_task_vma_at(task, capacity)) return -RELIEFOS_ENOMEM;
    *index_out = capacity;
    return 0;
}

/**
 * Task vma attrs match.
 * @param vma Value supplied by the caller.
 * @param prot Value supplied by the caller.
 * @param flags Identifier or flags controlling the operation.
 * @return The value or status produced by the operation.
 */
static int task_vma_attrs_match(const struct task_vma *vma, uint64_t prot, uint32_t flags)
{
    return vma && vma->used && vma->prot == (uint32_t)prot && vma->flags == flags;
}

/**
 * Storage nodes equal.
 * @param a Value supplied by the caller.
 * @param b Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static int storage_nodes_equal(const struct storage_node *a, const struct storage_node *b)
{
    return a && b &&
           a->type == b->type &&
           a->flags == b->flags &&
           a->first_cluster == b->first_cluster &&
           a->volume_id == b->volume_id &&
           a->size == b->size;
}

/**
 * Task vma file attrs match.
 * @param vma Value supplied by the caller.
 * @param file_node Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static int task_vma_file_attrs_match(const struct task_vma *vma,
                                     const struct storage_node *file_node)
{
    if (!vma || !(vma->flags & TASK_VMA_FLAG_FILE)) {
        return 1;
    }
    return storage_nodes_equal(&vma->file_node, file_node) &&
           file_node && vma->file_limit == file_node->size;
}

/** @brief Clear one retired VMA after its user PTEs have been removed.
 * @param vma Owned metadata slot, nullable; all backing references are consumed.
 * Execution-owned task context without graph/module locks. Final device/OFD,
 * executable and inode puts finish before zeroing; callbacks may perform I/O.
 */
void task_vma_clear(struct task_vma *vma)
{
    if (vma) {
        sysv_shm_vma_release(sched_current_task(), vma);
        device_vma_close(vma);
        device_mapping_put(vma->device_mapping);
        if (vma->mapping_file) task_file_put(vma->mapping_file);
        vfs_exec_source_put(vma->exec_source);
        (void)storage_inode_put(vma->inode);
        *vma = (struct task_vma){0};
    }
}

/**
 * @brief Give a copied file VMA independent OFD/ELF pins.
 * @param dst Output pointer to the copied destination VMA whose file references
 *        do not yet own pins; may be null, in which case no fields are changed.
 * @param src Borrowed input pointer to a stable source VMA; its optional task_file or immutable ELF source are retained for dst. It may be null, in which
 *        case no fields are changed.
 * @return No value; installs independent backing and OFD pins in dst in place.
 *
 * No VMA-store lock is acquired and no VMA address bounds are changed here; the
 * caller keeps the source metadata stable and sets the destination segment's
 * range. The ELF source owns its provider path and deny-write guard; retaining
 * it allocates nothing. Execution ownership is required, without a graph lock.
 */
void task_vma_retain_file(struct task_vma *dst,
                                const struct task_vma *src)
{
    if (!dst || !src) return;
    dst->mapping_file = NULL;
    dst->exec_source = vfs_exec_source_get(src->exec_source);
    if (src->mapping_file)
        dst->mapping_file = task_file_get(src->mapping_file);
}

/** @brief Check a borrowed VMA slot against the live interval.
 * @param vma Borrowed slot, nullable. @param start Inclusive byte.
 * @param end Exclusive byte. @return True if the active slot covers the range.
 */
static bool vma_covers(const struct task_vma *vma, uint64_t start, uint64_t end)
{
    return vma && vma->used && start >= vma->start && end <= vma->end;
}

/** @brief Find an active VMA enclosing a nonempty byte interval.
 * @param task Execution-stabilized MM owner. @param start Inclusive byte.
 * @param end Exclusive byte. @return Borrowed slot, or NULL for a hole.
 *
 * The two cached slot indices allow alternating text/data faults to hit
 * without re-scanning. Never retain a pointer across growth, a split or a
 * release. Live VMAs are disjoint, so checking both bounds is sufficient
 * after slot reuse. Concurrent execution readers may replace the hint pair;
 * no store is needed on a hit and a lost update only reduces locality.
 */
struct task_vma *task_vma_containing(struct task_struct *task, uint64_t start, uint64_t end)
{
    if (!task) return NULL;
    struct task_address_space_state *mm = sched_task_mm(task);
    uint32_t capacity = sched_task_vma_capacity(task);
    uint64_t hints = __atomic_load_n(&mm->vma_lookup_hints, __ATOMIC_RELAXED);
    uint32_t recent = (uint32_t)hints, previous = (uint32_t)(hints >> 32);
    if (start < end) {
        if (recent < capacity) {
            struct task_vma *vma = sched_task_vma_at(task, recent);
            if (vma_covers(vma, start, end)) return vma;
        }
        if (previous != recent && previous < capacity) {
            struct task_vma *vma = sched_task_vma_at(task, previous);
            if (vma_covers(vma, start, end)) return vma;
        }
    }
    for (uint32_t i = 0; i < capacity; ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (vma_covers(vma, start, end)) {
            __atomic_store_n(&mm->vma_lookup_hints, ((uint64_t)recent << 32) | i,
                             __ATOMIC_RELAXED);
            return vma;
        }
    }
    return NULL;
}

/**
 * Task vma left adjacent.
 * @param task Value supplied by the caller.
 * @param start Value supplied by the caller.
 * @param prot Value supplied by the caller.
 * @param flags Identifier or flags controlling the operation.
 * @param file_node Value supplied by the caller.
 * @param file_offset Offset of the first mapped file byte.
 * @param max_prot Maximum protection authorized by the source description.
 * @param mapping_file Source OFD for mmap, NULL for anonymous/ELF metadata;
 *        adjacent mappings coalesce only when this OFD identity also matches.
 * @return The value or status produced by the operation.
 */
static struct task_vma *task_vma_left_adjacent(struct task_struct *task, uint64_t start,
                                                uint64_t prot, uint32_t flags,
                                                const struct storage_node *file_node,
                                                uint64_t file_offset, uint32_t max_prot,
                                       struct task_file *mapping_file)
{
    if (!task) {
        return NULL;
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (!vma) continue;
        if (task_vma_attrs_match(vma, prot, flags) && vma->max_prot == max_prot &&
            vma->end == start &&
            task_vma_file_attrs_match(vma, file_node) &&
            vma->mapping_file == mapping_file &&
            (!(flags & TASK_VMA_FLAG_FILE) ||
             vma->file_offset + (vma->end - vma->start) == file_offset)) {
            return vma;
        }
    }
    return NULL;
}

/**
 * Task vma right adjacent.
 * @param task Value supplied by the caller.
 * @param end Value supplied by the caller.
 * @param prot Value supplied by the caller.
 * @param flags Identifier or flags controlling the operation.
 * @param file_node Value supplied by the caller.
 * @param file_offset Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
static struct task_vma *task_vma_right_adjacent(struct task_struct *task, uint64_t end,
                                                 uint64_t prot, uint32_t flags,
                                                 const struct storage_node *file_node,
                                                 uint64_t file_offset,
                                                 uint64_t len, uint32_t max_prot,
                                       struct task_file *mapping_file)
{
    if (!task) {
        return NULL;
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (!vma) continue;
        if (task_vma_attrs_match(vma, prot, flags) && vma->max_prot == max_prot &&
            vma->start == end &&
            task_vma_file_attrs_match(vma, file_node) &&
            vma->mapping_file == mapping_file &&
            (!(flags & TASK_VMA_FLAG_FILE) ||
             file_offset + len == vma->file_offset)) {
            return vma;
        }
    }
    return NULL;
}

/**
 * Task vma can record mapping.
 * @param task Value supplied by the caller.
 * @param start Value supplied by the caller.
 * @param end Value supplied by the caller.
 * @param prot Value supplied by the caller.
 * @param flags Identifier or flags controlling the operation.
 * @param file_node Value supplied by the caller.
 * @param file_offset Offset of the first mapped file byte.
 * @param max_prot Maximum protection authorized by the source description.
 * @param mapping_file Source OFD for mmap, NULL for anonymous/ELF metadata;
 *        adjacent mappings coalesce only when this OFD identity also matches.
 * @return The value or status produced by the operation.
 */
int task_vma_can_record_mapping(struct task_struct *task, uint64_t start, uint64_t end,
                                       uint64_t prot, uint32_t flags,
                                       const struct storage_node *file_node,
                                       uint64_t file_offset, uint32_t max_prot,
                                       struct task_file *mapping_file)
{
    uint64_t len = end - start;
    if (flags & TASK_VMA_FLAG_DEVICE) return task_vma_free_slot(task) != NULL;
    return task_vma_left_adjacent(task, start, prot, flags, file_node, file_offset, max_prot, mapping_file) ||
           task_vma_right_adjacent(task, end, prot, flags, file_node, file_offset, len, max_prot, mapping_file) ||
           task_vma_free_slot(task);
}

/**
 * Task vma record mapping.
 * @param task Value supplied by the caller.
 * @param start Value supplied by the caller.
 * @param end Value supplied by the caller.
 * @param prot Value supplied by the caller.
 * @param flags Identifier or flags controlling the operation.
 * @param file_node Value supplied by the caller.
 * @param file_offset Offset of the first mapped file byte.
 * @param max_prot Maximum protection authorized by the source description.
 * @param mapping_file Source OFD for mmap, NULL for anonymous/ELF metadata;
 *        adjacent mappings coalesce only when this OFD identity also matches.
 * @return The value or status produced by the operation.
 */
int task_vma_record_mapping(struct task_struct *task, uint64_t start, uint64_t end,
                                   uint64_t prot, uint32_t flags,
                                   const struct storage_node *file_node,
                                   uint64_t file_offset, uint32_t max_prot,
                                   struct task_file *mapping_file)
{
    struct task_file *pin=mapping_file ? task_file_get(mapping_file) : NULL;
    if(mapping_file && !pin)return -RELIEFOS_ENOMEM;
    uint64_t len = end - start;
    struct task_vma *left = (flags & TASK_VMA_FLAG_DEVICE) ? NULL :
        task_vma_left_adjacent(task, start, prot, flags, file_node, file_offset, max_prot, pin);
    struct task_vma *right = (flags & TASK_VMA_FLAG_DEVICE) ? NULL :
        task_vma_right_adjacent(task, end, prot, flags, file_node, file_offset, len, max_prot, pin);
    if (left && right && left != right) {
        mm_context_vma_changed(sched_task_as(task));
        left->end = right->end;
        task_vma_clear(right);task_file_put(pin);
        return 0;
    }
    if (left) { mm_context_vma_changed(sched_task_as(task));left->end=end;task_file_put(pin);return 0; }
    if (right) {
        mm_context_vma_changed(sched_task_as(task));
        right->start=start;
        if(flags&TASK_VMA_FLAG_FILE)right->file_offset=file_offset;
        task_file_put(pin);return 0;
    }
    struct task_vma *slot=task_vma_free_slot(task);
    if(!slot){task_file_put(pin);return -RELIEFOS_ENOMEM;}
    struct storage_inode_ref *inode=NULL;
    int ret=file_node ? storage_inode_get(file_node,&inode) : 0;
    if(ret<0){task_file_put(pin);return ret;}
    mm_context_vma_changed(sched_task_as(task));
    *slot=(struct task_vma){.inode=inode,.mapping_file=pin,.used=1,.prot=(uint32_t)prot,
        .max_prot=max_prot,.flags=flags,.start=start,.end=end,.file_offset=file_offset,
        .file_limit=file_node ? file_node->size : 0};
    if(file_node)slot->file_node=*file_node;
    return 0;
}

/**
 * Task vma overlaps.
 * @param task Value supplied by the caller.
 * @param start Value supplied by the caller.
 * @param end Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int task_vma_overlaps(const struct task_struct *task, uint64_t start, uint64_t end)
{
    if (!task) {
        return 1;
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        const struct task_vma *vma = sched_task_vma_at((struct task_struct *)task, i);
        if (vma && vma->used && start < vma->end && end > vma->start) {
            return 1;
        }
    }
    return 0;
}

/**
 * Task vma count.
 * @param task Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
uint32_t task_vma_count(const struct task_struct *task)
{
    uint32_t count = 0;
    if (!task) {
        return 0;
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        const struct task_vma *vma = sched_task_vma_at((struct task_struct *)task, i);
        if (vma && vma->used) {
            ++count;
        }
    }
    return count;
}

uint64_t task_vma_total_bytes(const struct task_struct *task)
{
    uint64_t total = 0;
    if (!task) {
        return 0;
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        const struct task_vma *vma = sched_task_vma_at((struct task_struct *)task, i);
        if (!vma) continue;
        if (!vma->used || vma->end < vma->start) {
            continue;
        }
        if (UINT64_MAX - total < vma->end - vma->start) {
            return UINT64_MAX;
        }
        total += vma->end - vma->start;
    }
    const struct task_address_space_state *mm = sched_task_mm(task);
    uint64_t top = mm->initial_stack_top ? mm->initial_stack_top : task->stack_top;
    uint64_t low = mm->initial_stack_low ? mm->initial_stack_low : task->stack_low;
    if (top > low && low >= RELIEFNT_USER_BASE) {
        uint64_t stack_bytes = top - low;
        /* Initial stacks are not currently represented by ordinary VMAs. */
        for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
            const struct task_vma *vma = sched_task_vma_at((struct task_struct *)task, i);
            if (!vma || !vma->used) continue;
            uint64_t start = low > vma->start ? low : vma->start;
            uint64_t end = top < vma->end ? top : vma->end;
            if (end > start) stack_bytes -= end - start;
        }
        if (UINT64_MAX - total < stack_bytes) return UINT64_MAX;
        total += stack_bytes;
    }
    return total;
}

/** @brief Check the net address-space cost before publishing a mapping.
 * @param task Execution-owned MM. @param start Destination start.
 * @param end Destination end. @param retiring Bytes at a separate remap source.
 * @return True if the replacement fits the soft RLIMIT_AS. */
bool task_address_space_can_map(const struct task_struct *task, uint64_t start, uint64_t end,
                                uint64_t retiring)
{
    uint64_t limit = sched_task_limits(task)->as.rlim_cur & ~(PAGE_SIZE - 1ULL);
    if (sched_task_limits(task)->as.rlim_cur == LINUX_RLIM_INFINITY) return true;
    uint64_t used = task_vma_total_bytes(task), replaced = retiring;
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        const struct task_vma *vma = sched_task_vma_at((struct task_struct *)task, i);
        if (!vma || !vma->used) continue;
        uint64_t first = start > vma->start ? start : vma->start;
        uint64_t last = end < vma->end ? end : vma->end;
        if (last > first) replaced += last - first;
    }
    if (replaced > used) return false;
    used -= replaced;
    return used <= limit && end - start <= limit - used;
}

/** @brief Read the data limit used by Linux VMA admission.
 * @param task Execution-owned user task. @return Byte limit or LINUX_RLIM_INFINITY. */
uint64_t task_vma_data_limit(const struct task_struct *task)
{
    const struct linux_rlimit64 *limit = &sched_task_limits(task)->data;
    /* Linux uses the hard limit when the soft limit is zero (Valgrind). */
    return limit->rlim_cur ? limit->rlim_cur : limit->rlim_max;
}

/** @brief Count private writable VMA bytes outside a replacement interval.
 * @param task Execution-owned MM. @param start Excluded start or zero.
 * @param end Excluded end or zero. @return Virtual data size in bytes. */
uint64_t task_vma_data_bytes(const struct task_struct *task, uint64_t start, uint64_t end)
{
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        const struct task_vma *vma = sched_task_vma_at((struct task_struct *)task, i);
        if (!vma || !vma->used || !task_vma_is_data(vma->prot, vma->flags)) continue;
        uint64_t first = start > vma->start ? start : vma->start;
        uint64_t last = end < vma->end ? end : vma->end;
        bytes += vma->end - vma->start;
        if (last > first) bytes -= last - first;
    }
    return bytes;
}
