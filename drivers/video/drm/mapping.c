/* SPDX-License-Identifier: Apache-2.0 */
#include "file_ops.h"
#include "drm_internal.h"
#include <reliefnt/device_mapping.h>
#include <reliefnt/drm.h>
#include <linux/slab.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>
#include <linux/errno.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/file.h>
#include <linux/export.h>

struct drm_mapping_context {
    struct vm_area_struct initial;
    struct drm_gem_object *bo;
    struct file *file;
    uint64_t offset;
    int (*prepare_cpu)(struct drm_gem_object *bo);
};
/** @brief Release the sharing family's BO and original canonical OFD lease.
 * @param value Owned context with one BO and OFD reference.
 * Execution-owned task context without registry locks. BO pages retire before
 * the OFD's final backend close; the generic object still pins provider code.
 */
static void drm_mapping_release(void *value)
{
    struct drm_mapping_context *context=value;
    if (!context->initial.native_installed) drm_gem_vm_close(&context->initial);
    drm_gem_object_put(context->bo);
    fput(context->file);
}
/** @brief Free context after the final BO/OFD release has completed.
 * @param value Owned drained context, consumed once.
 * Task/execution ownership required; no dereference of the already retired BO.
 */
static void drm_mapping_destroy(void *value)
{kfree(value);}
/** @brief Resolve the actual BO page instead of assuming contiguous allocation.
 * @param value Retained BO context. @param offset In-bounds generic page offset.
 * @return Actual physical address or zero on overflow/invalid BO offset.
 * Execution-owned, no allocation, registry lock or reference transfer.
 */
static uint64_t drm_mapping_physical(void *value,uint64_t offset)
{
    const struct drm_mapping_context *context=value;
    return offset>UINT64_MAX-context->offset ? 0 : drm_bo_page_physical(context->bo,context->offset+offset);
}
static int drm_mapping_prepare_cpu(void *value, uint64_t offset, bool writable)
{
    struct drm_mapping_context *context = value;
    (void)offset;
    (void)writable;
    return context->prepare_cpu(context->bo);
}

/* The VFS supplies a page-aligned range and a pinned file. GEM offsets
 * select a BO on a card and are relative to the exported BO on DMA-BUF. */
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
    struct task_file *file = task_file_from_filp(filp);
    if (file->drm_prime_file) {
        int access = drm_prime_file_mmap(file, shared ? LINUX_MAP_SHARED : LINUX_MAP_PRIVATE, prot);
        if (access)
            return access;
    } else if (!file->drm_file) {
        return -EBADF;
    }
    if ((prot & VM_EXEC) || !(filp->f_mode & FMODE_READ))
        return -EACCES;
    if (!shared || offset > UINT64_MAX - length)
        return -EINVAL;
    uint32_t max_prot = VM_READ | ((filp->f_mode & FMODE_WRITE) ? VM_WRITE : 0);
    if (prot & ~max_prot)
        return -EACCES;
    struct drm_gem_object *bo=NULL;uint64_t bo_offset=0;
    int rc;
    if(file->drm_prime_file) {
        rc=drm_prime_mmap_bo(file,offset,length,&bo);bo_offset=offset;
    } else rc=drm_file_mmap_bo(file,offset,length,&bo,&bo_offset);
    if(rc)return rc;
    vma->vm_pgoff = bo_offset >> PAGE_SHIFT;
    vm_flags_clear(vma, VM_MAYEXEC | ((max_prot & VM_WRITE) ? 0 : VM_MAYWRITE));
    rc = bo_offset > bo->size ? -EINVAL : drm_gem_mmap_obj(bo, bo->size - bo_offset, vma);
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

static vm_fault_t drm_dma_fault(struct vm_fault *vmf)
{
    struct drm_gem_object *bo = vmf->vma->vm_private_data;
    if (vmf->pgoff >= (bo->size >> PAGE_SHIFT)) return VM_FAULT_SIGBUS;
    uint64_t phys = drm_bo_page_physical(bo, vmf->pgoff << PAGE_SHIFT);
    if (!phys || (phys & (PAGE_SIZE - 1))) return VM_FAULT_SIGBUS;
    return vmf_insert_pfn(vmf->vma, vmf->address, phys >> PAGE_SHIFT);
}

const struct vm_operations_struct drm_gem_dma_vm_ops = {
    .open = drm_gem_vm_open, .close = drm_gem_vm_close, .fault = drm_dma_fault,
};

/** @brief Keep an additional storage lease while any kernel alias can outlive
 * a user VMA. Eager mappings retain their preflight cache-policy checks.
 */
int drm_gem_dma_mmap(struct drm_gem_object *bo, struct vm_area_struct *vma)
{
    struct file *filp = vma->vm_file;
    if (!filp || vma->vm_pgoff > (bo->size >> PAGE_SHIFT)) return -EINVAL;
    uint64_t offset = vma->vm_pgoff << PAGE_SHIFT;
    uint64_t length = vma->vm_end - vma->vm_start;
    if (length > bo->size - offset) return -EINVAL;
    struct file *pin = get_file(filp);
    if (!pin) return -ENOMEM;
    struct drm_mapping_context *context = kzalloc(sizeof(*context), GFP_KERNEL);
    if (!context) {
        fput(pin);
        return -ENOMEM;
    }
    vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
    *context = (struct drm_mapping_context){
        .initial = *vma, .bo = bo, .file = pin, .offset = offset,
    };
    context->initial.vm_file = pin;
    static const struct device_mapping_operations operations = {
        .release = drm_mapping_release, .destroy = drm_mapping_destroy,
        .physical = drm_mapping_physical, .prepare_cpu = drm_mapping_prepare_cpu,
    };
    struct device_mapping_info info = {
        .length = length, .max_prot = (vma->vm_flags >> 4) & (VM_READ | VM_WRITE),
        .can_split = true, .can_move = true, .linux_vma = &context->initial,
    };
    struct task_file *file = task_file_from_filp(filp);
    const struct drm_driver *driver = file->drm_file ? file->drm_file->device->driver :
        drm_prime_mmap_driver(file);
    if (driver && driver->bo_cpu_access && !drm_bo_is_dumb(bo)) {
        context->prepare_cpu = driver->bo_cpu_access;
        info.access = drm_bo_mapping_access(bo);
        info.faultable = true;
    }
    int rc = device_mapping_create(THIS_MODULE, &operations, context, &info, &vma->native_mapping);
    if (rc) {
        fput(pin);
        kfree(context);
        return rc;
    }
    drm_gem_object_get(bo);
    return 0;
}
