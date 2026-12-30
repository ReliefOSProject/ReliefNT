/* SPDX-License-Identifier: Apache-2.0 */
#include "render.h"
#include <drm/drm_prime.h>
#include "vmwgfx_bo.h"
#include <linux/err.h>
#include <linux/iosys-map.h>
#include <linux/slab.h>

/** @brief Revoke the targeted GMR/MOB on every primary, render and DMA-BUF view. */
void vmw_bo_unmap(struct vmw_bo *bo)
{
    struct drm_gem_object *obj = &bo->base;
    if (!bo->exposed) return;
    unmap_mapping_range(obj->dev->anon_inode->i_mapping,
                        drm_vma_node_offset_addr(&obj->vma_node), obj->size, 1);
    bo->exposed = false;
    bo->writable = false;
}

static vm_fault_t vmw_bo_vm_fault(struct vm_fault *vmf)
{
    struct drm_gem_object *obj = vmf->vma->vm_private_data;
    struct vmw_bo *bo = gem_to_vmw_bo(obj);
    pgoff_t index = vmf->pgoff - drm_vma_node_start(&obj->vma_node);
    if (index >= obj->size >> PAGE_SHIFT) return VM_FAULT_SIGBUS;
    bool writable = vmf->vma->vm_flags & VM_MAYWRITE;
    if (!bo->is_dumb && (!bo->exposed || (writable && !bo->writable))) {
        int ret = svga_surface_cpu_access(obj);
        if (ret) return ret == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
    }
    vm_fault_t ret = vmf_insert_pfn(vmf->vma, vmf->address, (bo->dma_addr >> PAGE_SHIFT) + index);
    if (!(ret & VM_FAULT_ERROR)) {
        bo->exposed = true;
        if (writable && !bo->writable) {
            if (!++bo->write_epoch) ++bo->write_epoch;
            bo->writable = true;
        }
    }
    return ret;
}

static const struct vm_operations_struct vmw_bo_vm_ops = {
    .open = drm_gem_vm_open, .close = drm_gem_vm_close, .fault = vmw_bo_vm_fault,
};

static void vmw_bo_free(struct drm_gem_object *obj)
{
    struct vmw_bo *bo = gem_to_vmw_bo(obj);
    if (bo->vaddr) dma_free_coherent(obj->dev->dev, obj->size, bo->vaddr, bo->dma_addr);
    drm_gem_object_release(obj);
    kfree(bo);
}

static struct sg_table *vmw_bo_get_sg_table(struct drm_gem_object *obj)
{
    struct vmw_bo *bo = gem_to_vmw_bo(obj);
    struct sg_table *sgt = kmalloc(sizeof(*sgt), GFP_KERNEL);
    if (!sgt) return ERR_PTR(-ENOMEM);
    int ret = dma_get_sgtable(obj->dev->dev, sgt, bo->vaddr, bo->dma_addr, obj->size);
    if (ret) {
        kfree(sgt);
        return ERR_PTR(ret);
    }
    return sgt;
}

static int vmw_bo_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    iosys_map_set_vaddr(map, gem_to_vmw_bo(obj)->vaddr);
    return 0;
}

static int vmw_prime_begin_cpu_access(struct dma_buf *buf, enum dma_data_direction direction)
{
    (void)direction;
    return svga_surface_cpu_access(buf->priv);
}

static const struct dma_buf_ops vmw_prime_dmabuf_ops = {
    .attach = drm_gem_map_attach, .detach = drm_gem_map_detach,
    .map_dma_buf = drm_gem_map_dma_buf, .unmap_dma_buf = drm_gem_unmap_dma_buf,
    .vmap = drm_gem_dmabuf_vmap, .vunmap = drm_gem_dmabuf_vunmap,
    .mmap = drm_gem_dmabuf_mmap, .begin_cpu_access = vmw_prime_begin_cpu_access,
    .release = drm_gem_dmabuf_release,
};

static struct dma_buf *vmw_prime_export(struct drm_gem_object *obj, int flags)
{
    struct dma_buf_export_info info = {
        .exp_name = "vmwgfx", .owner = THIS_MODULE, .ops = &vmw_prime_dmabuf_ops,
        .size = obj->size, .flags = flags, .priv = obj, .resv = obj->resv,
    };
    return drm_gem_dmabuf_export(obj->dev, &info);
}

struct drm_gem_object *vmw_gem_prime_import(struct drm_device *dev, struct dma_buf *buf)
{
    if (buf->ops == &vmw_prime_dmabuf_ops) {
        struct drm_gem_object *obj = buf->priv;
        if (obj->dev == dev) {
            drm_gem_object_get(obj);
            return obj;
        }
    }
    return drm_gem_prime_import(dev, buf);
}

static const struct drm_gem_object_funcs vmw_bo_funcs = {
    .export = vmw_prime_export,
    .free = vmw_bo_free, .get_sg_table = vmw_bo_get_sg_table,
    .vm_ops = &vmw_bo_vm_ops, .vmap = vmw_bo_vmap,
};

/** @brief Reserve the DMA extent used by GMR1, GMR2 and MOB page tables. */
int vmw_bo_create(struct drm_device *dev, size_t size, struct drm_gem_object **out)
{
    if (!size || !PAGE_ALIGN(size) || PAGE_ALIGN(size) > UINT32_MAX) return -EINVAL;
    struct vmw_bo *bo = kzalloc(sizeof(*bo), GFP_KERNEL);
    if (!bo) return -ENOMEM;
    struct drm_gem_object *obj = &bo->base;
    drm_gem_private_object_init(dev, obj, PAGE_ALIGN(size));
    obj->funcs = &vmw_bo_funcs;
    int ret = drm_gem_create_mmap_offset(obj);
    if (!ret) {
        bo->vaddr = dma_alloc_coherent(dev->dev, obj->size, &bo->dma_addr, GFP_KERNEL);
        if (!bo->vaddr) ret = -ENOMEM;
    }
    if (ret) {
        drm_gem_object_put(obj);
        return ret;
    }
    *out = obj;
    return 0;
}

int vmw_bo_create_handle(struct drm_file *file, size_t size, bool dumb, u32 *handle, u64 *offset)
{
    struct drm_gem_object *obj;
    int ret = vmw_bo_create(file->minor->dev, size, &obj);
    if (ret) return ret;
    gem_to_vmw_bo(obj)->is_dumb = dumb;
    ret = drm_gem_handle_create(file, obj, handle);
    if (!ret && offset) *offset = drm_vma_node_offset_addr(&obj->vma_node);
    drm_gem_object_put(obj);
    return ret;
}
