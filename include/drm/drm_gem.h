/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_GEM_H
#define RELIEFNT_DRM_GEM_H
#include <linux/kref.h>
#include <linux/dma-resv.h>

struct drm_device;
struct file;
struct vm_area_struct;
struct vm_operations_struct;
int drm_gem_mmap(struct file *file, struct vm_area_struct *vma);
struct drm_file;
struct drm_gem_object;
struct sg_table;

struct drm_gem_object_funcs {
    void (*free)(struct drm_gem_object *obj);
    struct sg_table *(*get_sg_table)(struct drm_gem_object *obj);
    int (*open)(struct drm_gem_object *obj, struct drm_file *file);
    void (*close)(struct drm_gem_object *obj, struct drm_file *file);
    int (*mmap)(struct drm_gem_object *obj, struct vm_area_struct *vma);
    const struct vm_operations_struct *vm_ops;
};

/* A driver embeds this base in its storage object. All live handles together
 * hold one reference. Framebuffers, DMA jobs, exports and VMAs own separate
 * references and can therefore survive final handle deletion. */
struct drm_gem_object {
    struct kref refcount;
    unsigned int handle_count;
    struct drm_device *dev;
    size_t size;
    const struct drm_gem_object_funcs *funcs;
    struct dma_resv *resv;
    struct dma_resv _resv;
    struct dma_buf *dma_buf;
    struct dma_buf_attachment *import_attach;
};

void drm_gem_private_object_init(struct drm_device *dev, struct drm_gem_object *obj, size_t size);
void drm_gem_object_get(struct drm_gem_object *obj);
void drm_gem_object_put(struct drm_gem_object *obj);
void drm_gem_vm_open(struct vm_area_struct *vma);
void drm_gem_vm_close(struct vm_area_struct *vma);
int drm_gem_mmap_obj(struct drm_gem_object *obj, unsigned long obj_size,
                     struct vm_area_struct *vma);
int drm_gem_handle_create(struct drm_file *file, struct drm_gem_object *obj, uint32_t *handle);
int drm_gem_handle_delete(struct drm_file *file, uint32_t handle);
struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, uint32_t handle);
#endif
