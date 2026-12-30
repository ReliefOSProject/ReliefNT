/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_GEM_TTM_HELPER_H
#define DRM_GEM_TTM_HELPER_H
#include <drm/drm_device.h>
#include <drm/ttm/ttm_bo.h>

#define drm_gem_ttm_of_gem(obj) container_of(obj, struct ttm_buffer_object, base)

int drm_gem_ttm_vmap(struct drm_gem_object *obj, struct iosys_map *map);
void drm_gem_ttm_vunmap(struct drm_gem_object *obj, struct iosys_map *map);
int drm_gem_ttm_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma);
int drm_gem_ttm_dumb_map_offset(struct drm_file *file, struct drm_device *dev,
                                 u32 handle, u64 *offset);
#endif
