/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_drv.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_prime.h>
#include <drm/drm_mode.h>
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/slab.h>

const struct vm_operations_struct drm_gem_dma_vm_ops = {
    .open = drm_gem_vm_open,
    .close = drm_gem_vm_close,
};
EXPORT_SYMBOL_GPL(drm_gem_dma_vm_ops);

/** @brief Map a contiguous GEM allocation at the object-relative page offset. */
int drm_gem_dma_mmap(struct drm_gem_dma_object *dma, struct vm_area_struct *vma)
{
    struct drm_gem_object *obj = &dma->base;
    vma->vm_pgoff -= drm_vma_node_start(&obj->vma_node);
    vm_flags_clear(vma, VM_PFNMAP);
    vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
    if (!dma->vaddr) return -ENXIO;
    return dma_mmap_attrs(obj->dev->dev, vma, dma->vaddr, dma->dma_addr, obj->size,
                          dma->map_noncoherent ? 0 : DMA_ATTR_WRITE_COMBINE);
}
EXPORT_SYMBOL_GPL(drm_gem_dma_mmap);

void drm_gem_dma_free(struct drm_gem_dma_object *dma)
{
    struct drm_gem_object *obj = &dma->base;
    if (obj->import_attach) drm_prime_gem_destroy(obj, dma->sgt);
    else if (dma->vaddr)
        dma_free_coherent(obj->dev->dev, obj->size, dma->vaddr, dma->dma_addr);
    drm_gem_object_release(obj);
    kfree(dma);
}
EXPORT_SYMBOL_GPL(drm_gem_dma_free);

struct sg_table *drm_gem_dma_get_sg_table(struct drm_gem_dma_object *dma)
{
    struct sg_table *sgt = kmalloc(sizeof(*sgt), GFP_KERNEL);
    if (!sgt) return ERR_PTR(-ENOMEM);
    int ret = dma_get_sgtable(dma->base.dev->dev, sgt, dma->vaddr,
                              dma->dma_addr, dma->base.size);
    if (ret) {
        kfree(sgt);
        return ERR_PTR(ret);
    }
    return sgt;
}
EXPORT_SYMBOL_GPL(drm_gem_dma_get_sg_table);

int drm_gem_dma_vmap(struct drm_gem_dma_object *dma_obj, struct iosys_map *map)
{
    if (!dma_obj || !map) return -EINVAL;
    if (!dma_obj->vaddr) return -EOPNOTSUPP;
    iosys_map_set_vaddr(map, dma_obj->vaddr);
    return 0;
}
EXPORT_SYMBOL_GPL(drm_gem_dma_vmap);

static const struct drm_gem_object_funcs dma_funcs = {
    .free = drm_gem_dma_object_free, .get_sg_table = drm_gem_dma_object_get_sg_table,
    .vmap = drm_gem_dma_object_vmap, .mmap = drm_gem_dma_object_mmap,
    .vm_ops = &drm_gem_dma_vm_ops,
};

static struct drm_gem_dma_object *dma_object_create(struct drm_device *dev, size_t size)
{
    if (!size || !PAGE_ALIGN(size)) return ERR_PTR(-EINVAL);
    size = PAGE_ALIGN(size);
    struct drm_gem_dma_object *dma;
    if (dev->driver->gem_create_object) {
        struct drm_gem_object *obj = dev->driver->gem_create_object(dev, size);
        if (IS_ERR(obj)) return ERR_CAST(obj);
        if (!obj) return ERR_PTR(-ENOMEM);
        dma = to_drm_gem_dma_obj(obj);
    } else {
        dma = kzalloc(sizeof(*dma), GFP_KERNEL);
        if (!dma) return ERR_PTR(-ENOMEM);
    }
    if (!dma->base.funcs) dma->base.funcs = &dma_funcs;
    drm_gem_private_object_init(dev, &dma->base, size);
    int ret = drm_gem_create_mmap_offset(&dma->base);
    if (ret) {
        drm_gem_object_put(&dma->base);
        return ERR_PTR(ret);
    }
    return dma;
}

/** @brief Allocate a single device-visible range with a persistent CPU mapping. */
struct drm_gem_dma_object *drm_gem_dma_create(struct drm_device *dev, size_t size)
{
    struct drm_gem_dma_object *dma = dma_object_create(dev, size);
    if (IS_ERR(dma)) return dma;
    dma->vaddr = dma_alloc_coherent(dev->dev, dma->base.size, &dma->dma_addr, GFP_KERNEL);
    if (!dma->vaddr) {
        drm_gem_object_put(&dma->base);
        return ERR_PTR(-ENOMEM);
    }
    return dma;
}
EXPORT_SYMBOL_GPL(drm_gem_dma_create);

struct drm_gem_object *drm_gem_dma_prime_import_sg_table(struct drm_device *dev,
                             struct dma_buf_attachment *attach, struct sg_table *sgt)
{
    if (drm_prime_get_contiguous_size(sgt) < attach->dmabuf->size)
        return ERR_PTR(-EINVAL);
    struct drm_gem_dma_object *dma = dma_object_create(dev, attach->dmabuf->size);
    if (IS_ERR(dma)) return ERR_CAST(dma);
    dma->dma_addr = sg_dma_address(sgt->sgl);
    dma->sgt = sgt;
    return &dma->base;
}
EXPORT_SYMBOL_GPL(drm_gem_dma_prime_import_sg_table);

int drm_gem_dma_dumb_create_internal(struct drm_file *file, struct drm_device *dev,
                                     struct drm_mode_create_dumb *args)
{
    u64 row = ((u64)args->width * args->bpp + 7) >> 3;
    if (row > UINT32_MAX) return -EINVAL;
    if (row > args->pitch) args->pitch = row;
    u64 bytes = (u64)args->pitch * args->height;
    if (bytes > args->size) args->size = bytes;
    struct drm_gem_dma_object *dma = drm_gem_dma_create(dev, args->size);
    if (IS_ERR(dma)) return PTR_ERR(dma);
    int ret = drm_gem_handle_create(file, &dma->base, &args->handle);
    drm_gem_object_put(&dma->base);
    return ret;
}
EXPORT_SYMBOL_GPL(drm_gem_dma_dumb_create_internal);

int drm_gem_dma_dumb_create(struct drm_file *file, struct drm_device *dev,
                            struct drm_mode_create_dumb *args)
{
    args->pitch = 0;
    args->size = 0;
    return drm_gem_dma_dumb_create_internal(file, dev, args);
}
EXPORT_SYMBOL_GPL(drm_gem_dma_dumb_create);
