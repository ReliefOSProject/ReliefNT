/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/dma-resv.h>

#include <linux/err.h>
#include <linux/slab.h>

static void virtio_gpu_free_object(struct drm_gem_object *obj);

static vm_fault_t virtio_gpu_fault(struct vm_fault *vmf)
{
    struct drm_gem_object *obj = vmf->vma->vm_private_data;
    struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
    if (vmf->pgoff >= (obj->size >> PAGE_SHIFT) ||
        bo->resource.error || (bo->resource.gpu && bo->resource.gpu->fault))
        return VM_FAULT_SIGBUS;
    struct page *page = bo->base.pages[vmf->pgoff];
    return vmf_insert_page(vmf->vma, vmf->address, page);
}

static const struct vm_operations_struct virtio_gpu_vm_ops = {
    .open = drm_gem_vm_open, .close = drm_gem_vm_close, .fault = virtio_gpu_fault,
};

static int virtio_gpu_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
    if (!bo->base.pages) return -ENXIO;
    vma->vm_pgoff -= drm_vma_node_start(&obj->vma_node);
    vm_flags_set(vma, VM_MIXEDMAP | VM_DONTEXPAND | VM_DONTDUMP);
    return 0;
}

static struct sg_table *virtio_gpu_get_sg_table(struct drm_gem_object *obj)
{
    struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
    return drm_prime_pages_to_sg(obj->dev, bo->base.pages, obj->size >> PAGE_SHIFT);
}

static const struct drm_gem_object_funcs virtio_gpu_gem_funcs = {
    .free = virtio_gpu_free_object, .get_sg_table = virtio_gpu_get_sg_table,
    .mmap = virtio_gpu_mmap, .vm_ops = &virtio_gpu_vm_ops,
    .vmap = drm_gem_shmem_object_vmap, .vunmap = drm_gem_shmem_object_vunmap,
};

struct vg_resource *virtio_gpu_resource(const struct drm_gem_object *obj)
{
    if (!obj || obj->funcs != &virtio_gpu_gem_funcs) return NULL;
    struct vg_resource *r = &gem_to_virtio_gpu_obj(obj)->resource;
    return r->id ? r : NULL;
}

/** @brief Prepare a native or imported GEM object before publishing a handle. */
static struct drm_gem_object *virtio_gpu_object_alloc(struct drm_device *dev,
                                                      size_t size, struct sg_table *sgt)
{
    size = PAGE_ALIGN(size);
    if (!size || size >> PAGE_SHIFT > INT32_MAX) return ERR_PTR(-EINVAL);
    struct virtio_gpu_object *bo = kzalloc(sizeof(*bo), GFP_KERNEL);
    if (!bo) return ERR_PTR(-ENOMEM);
    struct drm_gem_object *obj = &bo->base.base;
    obj->funcs = &virtio_gpu_gem_funcs;
    INIT_LIST_HEAD(&bo->base.madv_list);
    bo->base.pages_mark_dirty_on_put = true;
    if (sgt) {
        drm_gem_private_object_init(dev, obj, size);
    } else {
        int ret = drm_gem_object_init(dev, obj, size);
        if (ret) {
            kfree(bo);
            return ERR_PTR(ret);
        }
    }
    drm_dev_get(dev);
    int ret = drm_gem_create_mmap_offset(obj);
    if (!ret && !sgt) ret = drm_gem_shmem_pin(&bo->base);
    if (ret) {
        drm_gem_object_put(obj);
        return ERR_PTR(ret);
    }
    bo->base.sgt = sgt;
    return obj;
}

struct drm_gem_object *virtio_gpu_object_create(struct drm_device *dev, size_t size)
{
    return virtio_gpu_object_alloc(dev, size, NULL);
}

struct drm_gem_object *virtio_gpu_gem_prime_import_sg_table(struct drm_device *dev,
                                   struct dma_buf_attachment *attach, struct sg_table *sgt)
{
    struct drm_gem_object *obj = virtio_gpu_object_alloc(dev, attach->dmabuf->size, sgt);
    if (IS_ERR(obj)) return obj;
    obj->import_attach = attach;
    obj->resv = attach->dmabuf->resv;
    /* DMA-only imports can be scanned out even when no CPU pages are available. */
    drm_gem_shmem_pin(to_drm_gem_shmem_obj(obj));
    return obj;
}

/** @brief The PRIME attachment owns imported mappings. Local storage is mapped
 * once per resource and remains mapped through the final host unref or reset.
 */
static int attach_backing(struct vg_resource *r, struct drm_gem_object *bo)
{
    struct vg_device *vg = r->gpu;
    struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(bo);
    struct sg_table *sgt = shmem->sgt;
    if (!sgt) {
        if (!bo->funcs->get_sg_table) return -EOPNOTSUPP;
        sgt = bo->funcs->get_sg_table(bo);
        if (IS_ERR_OR_NULL(sgt)) return sgt ? PTR_ERR(sgt) : -ENOMEM;
        int rc = dma_map_sgtable(vg->dev, sgt, DMA_BIDIRECTIONAL, 0);
        if (rc) {
            sg_free_table(sgt);
            kfree(sgt);
            return rc;
        }
        shmem->sgt = sgt;
    }
    struct virtio_gpu_resource_attach_backing *cmd;
    struct virtio_gpu_mem_entry *entries;
    if (!sgt->nents || sgt->nents > (VG_MAX_COMMAND - sizeof(*cmd)) / sizeof(*entries))
        return -E2BIG;
    size_t bytes = sizeof(*cmd) + sgt->nents * sizeof(*entries);
    cmd = kzalloc(bytes, GFP_KERNEL);
    if (!cmd) return -ENOMEM;
    cmd->hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    cmd->resource_id = r->id;
    cmd->nr_entries = sgt->nents;
    entries = (struct virtio_gpu_mem_entry *)(cmd + 1);
    struct scatterlist *sg;
    unsigned int i;
    for_each_sgtable_dma_sg(sgt, sg, i) {
        entries[i].addr = sg_dma_address(sg);
        entries[i].length = sg_dma_len(sg);
    }
    int rc = vg_command(vg, cmd, bytes, NULL, 0, VIRTIO_GPU_RESP_OK_NODATA);
    kfree(cmd);
    return rc;
}

/** @brief Create the host resource and attach exactly the allocated GEM extent.
 * @param bo Exclusive GEM allocation. @param p Copied dimensions/format.
 * @param virgl True for a VirGL resource. @return Zero or errno; task context.
 * Device addresses refer only to driver-owned pages, never user virtual memory.
 */
int vg_resource_create(struct drm_gem_object *bo,const struct drm_virtgpu_resource_create *p,bool virgl)
{
    if(!bo || !p || virtio_gpu_resource(bo) || !p->width || !p->height ||
        p->target>8 || p->last_level>15 || p->array_size>2048 || p->depth>2048 ||
        p->height>VG_MAX_HEIGHT || (p->target && p->width>VG_MAX_WIDTH) ||
        p->nr_samples>64 || (p->flags&~VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP))return -EINVAL;
    if(!virgl && (p->target!=2 || p->depth>1 || p->array_size>1 || p->last_level ||
        p->nr_samples>1 ||
        (p->format!=VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM && p->format!=VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM) ||
        (uint64_t)p->width*p->height*4>bo->size ||
        (p->stride && p->stride!=(uint64_t)p->width*4)))return -EINVAL;
    struct vg_device *vg = to_vg(bo->dev);
    if (!vg || !vg->ready || vg->fault) return -ENODEV;
    if(vg->next_resource==UINT32_MAX)return -ENOSPC;
    struct vg_resource *r = &gem_to_virtio_gpu_obj(bo)->resource;
    *r=(struct vg_resource){.gpu = vg, .id=++vg->next_resource,.width=p->width,.height=p->height,
        .depth=p->depth ? p->depth : 1,.array_size=p->array_size ? p->array_size : 1,
        .format=p->format,.target=p->target,.levels=p->last_level+1,.virgl=virgl,
        .stride=p->stride ? p->stride : (p->target ? p->width*4 : 0)};
    int rc;
    if(virgl) {
        struct virtio_gpu_resource_create_3d command={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_CREATE_3D,
            .resource_id=r->id,.target=p->target,.format=p->format,.bind=p->bind,
            .width=p->width,.height=p->height,.depth=r->depth,.array_size=r->array_size,
            .last_level=p->last_level,.nr_samples=p->nr_samples,.flags=p->flags};
        rc=vg_command(vg, &command,sizeof(command),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    } else {
        struct virtio_gpu_resource_create_2d command={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
            .resource_id=r->id,.format=p->format,.width=p->width,.height=p->height};
        rc=vg_command(vg, &command,sizeof(command),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    }
    if (rc) { r->id = 0; return rc; }
    rc = attach_backing(r, bo);
    r->attached = !rc;
    return rc;
}

/** @brief Detach contexts and fence host destruction before returning GEM pages.
 * @param r Final resource. @return True only when host DMA has ended; false
 * quarantines its module pin and all backing memory. Task/execution context.
 */
static bool vg_resource_destroy(struct vg_resource *r)
{
    struct vg_device *vg = r ? r->gpu : NULL;
    if(!r)return true;
    int rc=vg_context_detach_resource(r);
    if(!rc && vg->vqs_ready && !vg->fault) {
        struct virtio_gpu_resource_unref command={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_UNREF,.resource_id=r->id};
        rc=vg_command(vg, &command,sizeof(command),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    }
    if((rc || vg->fault) && vg->vqs_ready && vg_device_fault(vg, -EIO))return false;
    return true;
}

/** @brief The host must acknowledge unref or reset before any backing is released. */
static void virtio_gpu_free_object(struct drm_gem_object *obj)
{
    struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
    struct drm_device *dev = obj->dev;
    if (!vg_resource_destroy(virtio_gpu_resource(obj))) return;
    struct sg_table *sgt = bo->base.sgt;
    if (sgt && !obj->import_attach) {
        dma_unmap_sgtable(dev->dev, sgt, DMA_BIDIRECTIONAL, 0);
        sg_free_table(sgt);
        kfree(sgt);
    }
    if (bo->base.pages) drm_gem_shmem_unpin(&bo->base);
    if (obj->import_attach) drm_prime_gem_destroy(obj, sgt);
    drm_gem_object_release(obj);
    kfree(bo);
    drm_dev_put(dev);
}

/** @brief Make CPU-written 2D pixels visible, then flush the chosen rectangle.
 * @param bo Retained resource BO. @param rect Valid damage bounds.
 * @return Zero or errno; for VirGL the host renderer already owns pixel contents.
 */
int vg_resource_upload(struct drm_gem_object *bo,struct virtio_gpu_rect rect)
{
    struct vg_device *vg = to_vg(bo->dev);
    struct vg_resource *r=virtio_gpu_resource(bo);
    if(!r || rect.x>r->width || rect.y>r->height || rect.width>r->width-rect.x ||
        rect.height>r->height-rect.y || !rect.width || !rect.height)return -EINVAL;
    if (virtio_gpu_resv_busy(bo, DMA_RESV_USAGE_WRITE, vg->fence_context)) return -EAGAIN;
    int rc=0;
    if(!r->virgl) {
        struct virtio_gpu_transfer_to_host_2d transfer={.hdr.type=VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
            .r=rect,.resource_id=r->id,.offset=(uint64_t)rect.y*r->width*4+(uint64_t)rect.x*4};
        rc=vg_command(vg, &transfer,sizeof(transfer),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    }
    return rc;
}

/** @brief Upload any CPU damage then fence its host display flush.
 * @param bo Retained BO. @param rect Valid damage rectangle.
 * @return Zero or transfer/flush errno; task context.
 */
int vg_resource_flush(struct drm_gem_object *bo,struct virtio_gpu_rect rect)
{
    struct vg_device *vg = to_vg(bo->dev);
    int rc=vg_resource_upload(bo,rect);if(rc)return rc;
    struct virtio_gpu_resource_flush flush={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_FLUSH,
        .r=rect,.resource_id=virtio_gpu_resource(bo)->id};
    return vg_command(vg, &flush,sizeof(flush),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
}

/** @brief Bind a resource rectangle or disable one hardware output.
 * @param scanout Output index. @param resource Host resource ID or zero.
 * @param rect Exact rectangle. @return Zero or protocol errno; task context.
 */
int vg_scanout(struct vg_device *vg, uint32_t scanout,uint32_t resource,struct virtio_gpu_rect rect)
{
    if(scanout>=vg->scanout_count)return -EINVAL;
    struct virtio_gpu_set_scanout command={.hdr.type=VIRTIO_GPU_CMD_SET_SCANOUT,
        .r=rect,.scanout_id=scanout,.resource_id=resource};
    return vg_command(vg, &command,sizeof(command),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
}
