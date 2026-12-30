#include <reliefnt/export.h>
#include "internal.h"
#include <reliefnt/exec_file.h>



struct task_vma *sched_task_vma_at(struct task_struct *task, uint32_t index)
{
    if (!task) {
        return NULL;
    }
    if (index < SCHED_TASK_VMA_MAX) {
        return &sched_task_mm(task)->vmas[index];
    }
    index -= SCHED_TASK_VMA_MAX;
    if (index >= sched_task_mm(task)->vma_extra_count) {
        uint32_t wanted = index + 1u;
        /* Slots up to capacity are already zeroed. Appending within that
         * allocation must not relocate existing VMA entries. Growth beyond
         * capacity can still move the store, so callers must reacquire VMA
         * pointers after requesting new slots. */
        if (wanted <= sched_task_mm(task)->vma_extra_capacity) {
            sched_task_mm(task)->vma_extra_count = wanted;
            return &sched_task_mm(task)->vma_extra[index];
        }
        uint32_t capacity = sched_task_mm(task)->vma_extra_capacity ? sched_task_mm(task)->vma_extra_capacity : 16u;
        struct task_vma *replacement;
        while (capacity < wanted) {
            if (capacity > UINT32_MAX / 2u) {
                return NULL;
            }
            capacity *= 2u;
        }
        replacement = (struct task_vma *)kernel_malloc(
            (size_t)capacity * sizeof(*replacement));
        if (!replacement) {
            return NULL;
        }
        for (uint32_t i = 0; i < capacity; ++i) {
            replacement[i] = (struct task_vma){0};
        }
        for (uint32_t i = 0; i < sched_task_mm(task)->vma_extra_count; ++i) {
            replacement[i] = sched_task_mm(task)->vma_extra[i];
        }
        if (sched_task_mm(task)->vma_extra) {
            kernel_free(sched_task_mm(task)->vma_extra);
        }
        sched_task_mm(task)->vma_extra = replacement;
        sched_task_mm(task)->vma_extra_capacity = capacity;
        sched_task_mm(task)->vma_extra_count = wanted;
    }
    return &sched_task_mm(task)->vma_extra[index];
}

uint32_t sched_task_vma_capacity(const struct task_struct *task)
{
    return task ? SCHED_TASK_VMA_MAX + sched_task_mm(task)->vma_extra_count : 0;
}

/** @brief Release all VMA and executable references of a retiring MM.
 * @param task Task whose final MM ownership has been established by caller,
 * or NULL. Borrowed copied resources must have been cleared before rollback.
 * Execution-owned task context; drops inode references before the executable
 * path's last provider pin. Final puts may perform I/O, so no scheduler,
 * filesystem graph or module-table spinlock may span this operation.
 */
void sched_task_vma_release(struct task_struct *task)
{
    if (!task) return;
    /* The address space has already retired. Count every VMA reference first,
     * so split ranges of the last view remain typed through its final callback. */
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (vma && vma->device_mapping) device_mapping_retire_begin(vma->device_mapping);
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (vma && vma->device_mapping && vma->used && vma->end > vma->start)
            device_mapping_release_range(vma->device_mapping, vma->device_map_offset,
                                         vma->end - vma->start, true);
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (vma && vma->device_mapping) device_mapping_retire_end(vma->device_mapping);
    }
    for (uint32_t i = 0; i < sched_task_vma_capacity(task); ++i) {
        struct task_vma *vma = sched_task_vma_at(task, i);
        if (vma) {
            sysv_shm_vma_release(task, vma);
            if (vma->device_mapping) {
                device_vma_close(vma);
                device_mapping_put(vma->device_mapping);
            }
            if (vma->mapping_file) task_file_put(vma->mapping_file);
            vfs_exec_source_put(vma->exec_source);
            (void)storage_inode_put(vma->inode);
            vma->inode = NULL;
            vma->device_mapping = NULL;
            vma->mapping_file = NULL;
            vma->exec_source = NULL;
        }
    }
    if(sched_task_mm(task)->executable_denied_write)storage_inode_allow_write(sched_task_mm(task)->executable_inode);
    sched_task_mm(task)->executable_denied_write=false;
    (void)storage_inode_put(sched_task_mm(task)->executable_inode);
    sched_task_mm(task)->executable_inode = NULL;
    vfs_path_put(&sched_task_mm(task)->executable_path);
    if (!sched_task_mm(task)->vma_extra) return;
    kernel_free(sched_task_mm(task)->vma_extra);
    sched_task_mm(task)->vma_extra = NULL;
    sched_task_mm(task)->vma_extra_count = 0;
    sched_task_mm(task)->vma_extra_capacity = 0;
}

/** @brief Share an independently pinned device backing with a copied VMA.
 * @param dst Child VMA with no acquired device reference yet.
 * @param src Parent VMA retaining its original backing.
 * @return Zero or negative errno; failure leaves dst unowned. Execution-owned
 * task context, no backend callback or allocation spans fork/split admission.
 */
int sched_task_vma_retain_device(struct task_vma *dst,const struct task_vma *src)
{
    if(!dst || !src || !src->device_mapping)return 0;
    int rc=device_mapping_get(src->device_mapping);if(rc)return rc;
    rc=device_mapping_retain_range(src->device_mapping,src->device_map_offset,
                                   src->end-src->start);
    if(rc){device_mapping_put(src->device_mapping);return rc;}
    dst->device_mapping = src->device_mapping;
    dst->device_map_offset = src->device_map_offset;
    dst->device_private_data = src->device_private_data;
    device_vma_open(dst);
    return 0;
}

/** @brief Retain a copied VMA's source OFD/ELF provider.
 * @param dst Child VMA with no owned file pins yet, required.
 * @param src Parent VMA held stable under the execution transaction, required.
 * @return Zero or negative EINVAL/ENOMEM. No reference is transferred on failure;
 * Canonical OFD and ELF source references do not allocate; the latter keeps
 * provider code and immutable bytes alive through fork, split and lazy faults.
 */
int sched_task_vma_retain_file(struct task_vma *dst,
                                     const struct task_vma *src)
{
    struct task_file *mapping_file = NULL;
    if (!dst || !src) return -LINUX_EINVAL;
    if (src->mapping_file) {
        mapping_file = task_file_get(src->mapping_file);
        if (!mapping_file) return -LINUX_ENOMEM;
    }
    dst->mapping_file = mapping_file;
    dst->exec_source = vfs_exec_source_get(src->exec_source);
    return 0;
}
