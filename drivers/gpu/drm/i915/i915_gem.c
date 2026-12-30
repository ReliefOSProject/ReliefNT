/* SPDX-License-Identifier: Apache-2.0 */
#include "hd520.h"
#include "i915_gem_object.h"
#include <linux/err.h>
#include <linux/iosys-map.h>
#include <linux/slab.h>

static void i915_gem_object_free(struct drm_gem_object *obj)
{
    struct drm_i915_gem_object *bo = to_intel_bo(obj);
    if (bo->vaddr) dma_free_coherent(obj->dev->dev, obj->size, bo->vaddr, bo->dma_addr);
    drm_gem_object_release(obj);
    kfree(bo);
}

static struct sg_table *i915_gem_get_sg_table(struct drm_gem_object *obj)
{
    struct drm_i915_gem_object *bo = to_intel_bo(obj);
    struct sg_table *sgt = kmalloc(sizeof(*sgt), GFP_KERNEL);
    if (!sgt) return ERR_PTR(-ENOMEM);
    int ret = dma_get_sgtable(obj->dev->dev, sgt, bo->vaddr, bo->dma_addr, obj->size);
    if (!ret) return sgt;
    kfree(sgt);
    return ERR_PTR(ret);
}

static int i915_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    iosys_map_set_vaddr(map, to_intel_bo(obj)->vaddr);
    return 0;
}

static int i915_gem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    struct drm_i915_gem_object *bo = to_intel_bo(obj);
    vma->vm_pgoff -= drm_vma_node_start(&obj->vma_node);
    return dma_mmap_coherent(obj->dev->dev, vma, bo->vaddr, bo->dma_addr, obj->size);
}

static const struct vm_operations_struct i915_gem_vm_ops = {
    .open = drm_gem_vm_open, .close = drm_gem_vm_close,
};

static const struct drm_gem_object_funcs i915_gem_object_funcs = {
    .free = i915_gem_object_free, .get_sg_table = i915_gem_get_sg_table,
    .mmap = i915_gem_mmap, .vmap = i915_gem_vmap, .vm_ops = &i915_gem_vm_ops,
};

/** @brief Allocate a scanout source addressable by the Gen9 GGTT. */
int i915_gem_create_dumb(struct drm_file *file, struct drm_device *dev,
                          struct drm_mode_create_dumb *args)
{
    if (!args->size || args->size > HD520_PHY_LIMIT) return -EINVAL;
    struct drm_i915_gem_object *bo = kzalloc(sizeof(*bo), GFP_KERNEL);
    if (!bo) return -ENOMEM;
    struct drm_gem_object *obj = &bo->base;
    drm_gem_private_object_init(dev, obj, args->size);
    obj->funcs = &i915_gem_object_funcs;
    bo->vaddr = dma_alloc_coherent(dev->dev, obj->size, &bo->dma_addr, GFP_KERNEL);
    int ret = !bo->vaddr || bo->dma_addr > HD520_PHY_LIMIT - obj->size ? -ENOMEM : 0;
    if (!ret) ret = drm_gem_handle_create(file, obj, &args->handle);
    drm_gem_object_put(obj);
    return ret;
}
