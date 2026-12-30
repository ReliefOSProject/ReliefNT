/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DEVICE_VM_INTERNAL_H
#define RELIEFNT_DEVICE_VM_INTERNAL_H
#include <linux/mm.h>
#include <reliefnt/device_mapping.h>
#include <reliefnt/task/types.h>

/* A driver sees the offset of this VMA slice, never the original starting
 * address of the parent. Each clone has its own vm_private_data. */
static inline struct vm_area_struct device_vma_view(const struct task_vma *vma)
{
    struct vm_area_struct view = *device_mapping_info(vma->device_mapping)->linux_vma;
    view.vm_start = vma->start;
    view.vm_end = vma->end;
    view.vm_pgoff += vma->device_map_offset >> PAGE_SHIFT;
    view.vm_flags = (view.vm_flags & ~(VM_READ | VM_WRITE | VM_EXEC)) | vma->prot;
    view.vm_private_data = vma->device_private_data;
    view.native_mapping = vma->device_mapping;
    return view;
}
void device_vma_invalidate_pages(struct device_mmap_pages *backing,
                                 unsigned long first, unsigned long count);
#endif
