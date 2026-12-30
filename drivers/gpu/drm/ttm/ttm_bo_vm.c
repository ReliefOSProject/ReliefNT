/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/ttm/ttm_bo.h>
#include <linux/export.h>
#include <drm/drm_drv.h>
#include <drm/ttm/ttm_tt.h>
#include <linux/jiffies.h>

static vm_fault_t fault_error(int rc)
{
    if (rc == -ENOMEM) return VM_FAULT_OOM;
    if (rc == -EINTR || rc == -ERESTARTSYS) return VM_FAULT_NOPAGE;
    return VM_FAULT_SIGBUS;
}

vm_fault_t ttm_bo_vm_reserve(struct ttm_buffer_object *bo, struct vm_fault *vmf)
{
    (void)vmf;
    int ret = ttm_bo_reserve(bo, true, false, NULL);
    if (ret) return fault_error(ret);
    if (bo->ttm && (bo->ttm->page_flags & TTM_TT_FLAG_EXTERNAL) &&
        !(bo->ttm->page_flags & TTM_TT_FLAG_EXTERNAL_MAPPABLE)) {
        ttm_bo_unreserve(bo);
        return VM_FAULT_SIGBUS;
    }
    return 0;
}
EXPORT_SYMBOL(ttm_bo_vm_reserve);

/** @brief Resolve an absolute GEM offset against the current placement.
 * The reservation serializes this lookup with PTE revocation during eviction. */
vm_fault_t ttm_bo_vm_fault_reserved(struct vm_fault *vmf, pgprot_t prot, pgoff_t num_prefault)
{
    (void)prot;
    (void)num_prefault;
    struct ttm_buffer_object *bo = vmf->vma->vm_private_data;
    struct ttm_resource *res = bo->resource;
    pgoff_t index = vmf->pgoff - drm_vma_node_start(&bo->base.vma_node);
    if (!res || index >= PFN_UP(bo->base.size) || drm_dev_is_unplugged(bo->base.dev))
        return VM_FAULT_SIGBUS;
    long wait = dma_resv_wait_timeout(bo->base.resv, DMA_RESV_USAGE_KERNEL, true, 15 * HZ);
    if (wait <= 0) return fault_error((int)wait);
    int ret = ttm_mem_io_reserve(bo->bdev, res);
    if (ret) return fault_error(ret);
    unsigned long pfn;
    if (res->bus.is_iomem) {
        pfn = bo->bdev->funcs->io_mem_pfn ? bo->bdev->funcs->io_mem_pfn(bo, index) :
                                             PHYS_PFN(res->bus.offset) + index;
    } else {
        struct ttm_operation_ctx ctx = { .interruptible = true };
        if (!bo->ttm || index >= bo->ttm->num_pages) return VM_FAULT_SIGBUS;
        ret = ttm_tt_populate(bo->bdev, bo->ttm, &ctx);
        if (ret) return fault_error(ret);
        pfn = page_to_pfn(bo->ttm->pages[index]);
    }
    return vmf_insert_pfn(vmf->vma, vmf->address, pfn);
}
EXPORT_SYMBOL(ttm_bo_vm_fault_reserved);

vm_fault_t ttm_bo_vm_fault(struct vm_fault *vmf)
{
    struct ttm_buffer_object *bo = vmf->vma->vm_private_data;
    vm_fault_t result = ttm_bo_vm_reserve(bo, vmf);
    if (result) return result;
    int idx;
    if (drm_dev_enter(bo->base.dev, &idx)) {
        result = ttm_bo_vm_fault_reserved(vmf, vmf->vma->vm_page_prot, TTM_BO_VM_NUM_PREFAULT);
        drm_dev_exit(idx);
    } else {
        result = VM_FAULT_SIGBUS;
    }
    ttm_bo_unreserve(bo);
    return result;
}
EXPORT_SYMBOL(ttm_bo_vm_fault);

void ttm_bo_vm_open(struct vm_area_struct *vma)
{
    ttm_bo_get(vma->vm_private_data);
}
EXPORT_SYMBOL(ttm_bo_vm_open);

void ttm_bo_vm_close(struct vm_area_struct *vma)
{
    ttm_bo_put(vma->vm_private_data);
    vma->vm_private_data = NULL;
}
EXPORT_SYMBOL(ttm_bo_vm_close);

static const struct vm_operations_struct ttm_bo_vm_ops = {
    .fault = ttm_bo_vm_fault,
    .open = ttm_bo_vm_open,
    .close = ttm_bo_vm_close,
};

int ttm_bo_mmap_obj(struct vm_area_struct *vma, struct ttm_buffer_object *bo)
{
    if (!(vma->vm_flags & VM_MAYSHARE)) return -EINVAL;
    if (!vma->vm_ops) vma->vm_ops = &ttm_bo_vm_ops;
    vma->vm_private_data = ttm_bo_get(bo);
    vm_flags_set(vma, VM_PFNMAP | VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
    return 0;
}
EXPORT_SYMBOL(ttm_bo_mmap_obj);
