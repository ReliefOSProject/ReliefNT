/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRM_GEM_SHMEM_HELPER_H_
#define _DRM_GEM_SHMEM_HELPER_H_
#include <drm/drm_gem.h>
#include <linux/iosys-map.h>
#include <linux/mm.h>

struct drm_mode_create_dumb;

/** @brief GEM object backed by a reference-counted shmem page array. */
struct drm_gem_shmem_object {
    struct drm_gem_object base;
    struct page **pages;
    unsigned int pages_use_count;
    int madv;
    struct list_head madv_list;
    struct sg_table *sgt;
    void *vaddr;
    unsigned int vmap_use_count;
    bool pages_mark_dirty_on_put : 1;
    bool pages_mark_accessed_on_put : 1;
    bool map_wc : 1;
};

#define to_drm_gem_shmem_obj(obj) container_of(obj, struct drm_gem_shmem_object, base)

struct drm_gem_shmem_object *drm_gem_shmem_create(struct drm_device *dev, size_t size);
void drm_gem_shmem_free(struct drm_gem_shmem_object *shmem);
void drm_gem_shmem_put_pages(struct drm_gem_shmem_object *shmem);
int drm_gem_shmem_pin_locked(struct drm_gem_shmem_object *shmem);
void drm_gem_shmem_unpin_locked(struct drm_gem_shmem_object *shmem);
int drm_gem_shmem_pin(struct drm_gem_shmem_object *shmem);
void drm_gem_shmem_unpin(struct drm_gem_shmem_object *shmem);
int drm_gem_shmem_madvise(struct drm_gem_shmem_object *shmem, int madv);
int drm_gem_shmem_vmap(struct drm_gem_shmem_object *shmem, struct iosys_map *map);
void drm_gem_shmem_vunmap(struct drm_gem_shmem_object *shmem, struct iosys_map *map);
int drm_gem_shmem_mmap(struct drm_gem_shmem_object *shmem, struct vm_area_struct *vma);
struct sg_table *drm_gem_shmem_get_sg_table(struct drm_gem_shmem_object *shmem);
struct sg_table *drm_gem_shmem_get_pages_sgt(struct drm_gem_shmem_object *shmem);
struct drm_gem_object *drm_gem_shmem_prime_import_sg_table(struct drm_device *dev,
                                   struct dma_buf_attachment *attach, struct sg_table *sgt);
int drm_gem_shmem_dumb_create(struct drm_file *file, struct drm_device *dev,
                               struct drm_mode_create_dumb *args);
extern const struct vm_operations_struct drm_gem_shmem_vm_ops;

static inline void drm_gem_shmem_object_free(struct drm_gem_object *obj)
{
    drm_gem_shmem_free(to_drm_gem_shmem_obj(obj));
}
static inline int drm_gem_shmem_object_pin(struct drm_gem_object *obj)
{
    return drm_gem_shmem_pin_locked(to_drm_gem_shmem_obj(obj));
}
static inline void drm_gem_shmem_object_unpin(struct drm_gem_object *obj)
{
    drm_gem_shmem_unpin_locked(to_drm_gem_shmem_obj(obj));
}
static inline struct sg_table *drm_gem_shmem_object_get_sg_table(struct drm_gem_object *obj)
{
    return drm_gem_shmem_get_sg_table(to_drm_gem_shmem_obj(obj));
}
static inline int drm_gem_shmem_object_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    return drm_gem_shmem_vmap(to_drm_gem_shmem_obj(obj), map);
}
static inline void drm_gem_shmem_object_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    drm_gem_shmem_vunmap(to_drm_gem_shmem_obj(obj), map);
}
static inline int drm_gem_shmem_object_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    return drm_gem_shmem_mmap(to_drm_gem_shmem_obj(obj), vma);
}

#define DRM_GEM_SHMEM_DRIVER_OPS \
    .gem_prime_import_sg_table = drm_gem_shmem_prime_import_sg_table, \
    .dumb_create = drm_gem_shmem_dumb_create
#endif
