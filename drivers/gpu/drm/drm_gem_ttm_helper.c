/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_gem_ttm_helper.h>
#include <linux/export.h>
#include <linux/module.h>

int drm_gem_ttm_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    return ttm_bo_vmap(drm_gem_ttm_of_gem(obj), map);
}
EXPORT_SYMBOL(drm_gem_ttm_vmap);

void drm_gem_ttm_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    ttm_bo_vunmap(drm_gem_ttm_of_gem(obj), map);
}
EXPORT_SYMBOL(drm_gem_ttm_vunmap);

/** @brief Transfer the initial GEM mapping reference to the TTM VM operations. */
int drm_gem_ttm_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    int rc = ttm_bo_mmap_obj(vma, drm_gem_ttm_of_gem(obj));
    if (!rc) drm_gem_object_put(obj);
    return rc;
}
EXPORT_SYMBOL(drm_gem_ttm_mmap);

int drm_gem_ttm_dumb_map_offset(struct drm_file *file, struct drm_device *dev,
                                 u32 handle, u64 *offset)
{
    struct drm_gem_object *obj = drm_gem_object_lookup(file, handle);
    if (!obj) return -ENOENT;
    int rc = obj->dev != dev || obj->import_attach ? -EINVAL : 0;
    if (!rc) *offset = drm_vma_node_offset_addr(&obj->vma_node);
    drm_gem_object_put(obj);
    return rc;
}
EXPORT_SYMBOL(drm_gem_ttm_dumb_map_offset);

MODULE_LICENSE("Apache-2.0");
