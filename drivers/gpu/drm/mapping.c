/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <reliefnt/device_mapping.h>
#include <linux/slab.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>
#include <linux/errno.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/file.h>
#include <linux/export.h>

/* A card mapping must match an offset authorized for this DRM file. */
int drm_gem_mmap(struct file *filp, struct vm_area_struct *vma)
{
    if (!filp || !vma || vma->vm_file != filp || vma->vm_start >= vma->vm_end ||
        ((vma->vm_start | vma->vm_end) & (PAGE_SIZE - 1)) ||
        vma->vm_pgoff > (UINT64_MAX >> PAGE_SHIFT))
        return -EINVAL;
    uint64_t length = vma->vm_end - vma->vm_start;
    uint64_t offset = vma->vm_pgoff << PAGE_SHIFT;
    uint32_t prot = vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC);
    bool shared = vma->vm_flags & VM_MAYSHARE;
    if (!filp->private_data) return -EBADF;
    if ((prot & VM_EXEC) || !(filp->f_mode & FMODE_READ))
        return -EACCES;
    if (!shared || offset > UINT64_MAX - length)
        return -EINVAL;
    uint32_t max_prot = VM_READ | ((filp->f_mode & FMODE_WRITE) ? VM_WRITE : 0);
    if (prot & ~max_prot)
        return -EACCES;
    struct drm_gem_object *bo = NULL;
    unsigned long size;
    int rc;
    {
        struct drm_file *priv = filp->private_data;
        struct drm_vma_offset_manager *mgr = priv->minor->dev->vma_offset_manager;
        drm_vma_offset_lock_lookup(mgr);
        struct drm_vma_offset_node *node =
            drm_vma_offset_exact_lookup_locked(mgr, vma->vm_pgoff, vma_pages(vma));
        if (node) {
            bo = container_of(node, struct drm_gem_object, vma_node);
            if (!kref_get_unless_zero(&bo->refcount)) bo = NULL;
        }
        drm_vma_offset_unlock_lookup(mgr);
        if (!bo) return -EINVAL;
        if (!drm_vma_node_is_allowed(node, priv)) {
            drm_gem_object_put(bo);
            return -EACCES;
        }
        size = drm_vma_node_size(node) << PAGE_SHIFT;
    }
    vm_flags_clear(vma, VM_MAYEXEC | ((max_prot & VM_WRITE) ? 0 : VM_MAYWRITE));
    rc = drm_gem_mmap_obj(bo, size, vma);
    drm_gem_object_put(bo);
    return rc;
}
EXPORT_SYMBOL(drm_gem_mmap);

/** @brief Each VMA owns its GEM reference independently of the handle. */
void drm_gem_vm_open(struct vm_area_struct *vma)
{
    drm_gem_object_get(vma->vm_private_data);
}
EXPORT_SYMBOL(drm_gem_vm_open);

void drm_gem_vm_close(struct vm_area_struct *vma)
{
    drm_gem_object_put(vma->vm_private_data);
}
EXPORT_SYMBOL(drm_gem_vm_close);

/** @brief Install a checked GEM object's mapping hooks and initial reference.
 * Callers must first authorize access and select the object-relative offset.
 */
int drm_gem_mmap_obj(struct drm_gem_object *obj, unsigned long size, struct vm_area_struct *vma)
{
    if (!obj || !obj->funcs || !vma || vma->vm_start >= vma->vm_end ||
        vma->vm_end - vma->vm_start > size)
        return -EINVAL;
    drm_gem_object_get(obj);
    vma->vm_private_data = obj;
    vma->vm_ops = obj->funcs->vm_ops;
    int ret = 0;
    if (obj->funcs->mmap)
        ret = obj->funcs->mmap(obj, vma);
    else if (!vma->vm_ops)
        ret = -EINVAL;
    else
        vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
    if (ret) {
        vma->vm_private_data = NULL;
        vma->vm_ops = NULL;
        drm_gem_object_put(obj);
    }
    return ret;
}
EXPORT_SYMBOL(drm_gem_mmap_obj);
