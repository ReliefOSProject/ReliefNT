/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_GEM_DMA_HELPER_H
#define RELIEFNT_DRM_GEM_DMA_HELPER_H
#include <drm/drm_gem.h>
#include <linux/container_of.h>
#include <linux/dma-mapping.h>
#include <linux/iosys-map.h>

struct drm_mode_create_dumb;
struct drm_gem_dma_object {
    struct drm_gem_object base;
    dma_addr_t dma_addr;
    struct sg_table *sgt;
    void *vaddr;
    bool map_noncoherent;
};
#define to_drm_gem_dma_obj(obj) container_of(obj, struct drm_gem_dma_object, base)

struct drm_gem_dma_object *drm_gem_dma_create(struct drm_device *drm, size_t size);
/** @brief Create a linear GEM buffer, preserving any larger driver pitch or size. */
int drm_gem_dma_dumb_create_internal(struct drm_file *file, struct drm_device *dev,
                                     struct drm_mode_create_dumb *args);
int drm_gem_dma_dumb_create(struct drm_file *file, struct drm_device *dev,
                            struct drm_mode_create_dumb *args);
struct drm_gem_object *drm_gem_dma_prime_import_sg_table(struct drm_device *dev,
                             struct dma_buf_attachment *attach, struct sg_table *sgt);
void drm_gem_dma_free(struct drm_gem_dma_object *dma_obj);
struct sg_table *drm_gem_dma_get_sg_table(struct drm_gem_dma_object *dma_obj);
int drm_gem_dma_vmap(struct drm_gem_dma_object *dma_obj, struct iosys_map *map);
int drm_gem_dma_mmap(struct drm_gem_dma_object *dma_obj, struct vm_area_struct *vma);
extern const struct vm_operations_struct drm_gem_dma_vm_ops;

static inline void drm_gem_dma_object_free(struct drm_gem_object *obj)
{
    drm_gem_dma_free(to_drm_gem_dma_obj(obj));
}
static inline struct sg_table *drm_gem_dma_object_get_sg_table(struct drm_gem_object *obj)
{
    return drm_gem_dma_get_sg_table(to_drm_gem_dma_obj(obj));
}
static inline int drm_gem_dma_object_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    return drm_gem_dma_vmap(to_drm_gem_dma_obj(obj), map);
}
static inline int drm_gem_dma_object_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    return drm_gem_dma_mmap(to_drm_gem_dma_obj(obj), vma);
}
#endif
