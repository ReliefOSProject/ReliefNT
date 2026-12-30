/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_GEM_H
#define RELIEFNT_DRM_GEM_H
#include <linux/kref.h>
#include <drm/drm_vma_manager.h>
#include <drm/drm_file.h>
#include <linux/dma-resv.h>

struct drm_device;
struct file;
struct vm_area_struct;
struct vm_operations_struct;
int drm_gem_mmap(struct file *file, struct vm_area_struct *vma);
struct drm_file;
struct drm_gem_object;
struct sg_table;
struct iosys_map;

/** @brief Standard GEM character device operations on native x86-64. */
#define DRM_GEM_FOPS \
    .open = drm_open, .release = drm_release, .unlocked_ioctl = drm_ioctl, \
    .compat_ioctl = NULL, .poll = drm_poll, .read = drm_read, \
    .llseek = noop_llseek, .mmap = drm_gem_mmap, .fop_flags = FOP_UNSIGNED_OFFSET

#define DEFINE_DRM_GEM_FOPS(name) \
    static const struct file_operations name = { .owner = THIS_MODULE, DRM_GEM_FOPS }

struct drm_gem_object_funcs {
    void (*free)(struct drm_gem_object *obj);
    struct dma_buf *(*export)(struct drm_gem_object *obj, int flags);
    int (*pin)(struct drm_gem_object *obj);
    void (*unpin)(struct drm_gem_object *obj);
    struct sg_table *(*get_sg_table)(struct drm_gem_object *obj);
    int (*open)(struct drm_gem_object *obj, struct drm_file *file);
    void (*close)(struct drm_gem_object *obj, struct drm_file *file);
    int (*vmap)(struct drm_gem_object *obj, struct iosys_map *map);
    void (*vunmap)(struct drm_gem_object *obj, struct iosys_map *map);
    int (*mmap)(struct drm_gem_object *obj, struct vm_area_struct *vma);
    const struct vm_operations_struct *vm_ops;
};

/* A driver embeds this base in its storage object. All live handles together
 * hold one reference. Framebuffers, DMA jobs, exports and VMAs own separate
 * references and can therefore survive final handle deletion. */
struct drm_gem_object {
    struct kref refcount;
    unsigned int handle_count;
    int name;
    struct drm_device *dev;
    struct file *filp;
    size_t size;
    struct drm_vma_offset_node vma_node;
    struct list_head lru_node;
    const struct drm_gem_object_funcs *funcs;
    struct dma_resv *resv;
    struct dma_resv _resv;
    struct dma_buf *dma_buf;
    struct dma_buf_attachment *import_attach;
};

int drm_gem_dumb_map_offset(struct drm_file *file, struct drm_device *dev, u32 handle, u64 *offset);
void drm_gem_private_object_init(struct drm_device *dev, struct drm_gem_object *obj, size_t size);
int drm_gem_object_init(struct drm_device *dev, struct drm_gem_object *obj, size_t size);
struct page **drm_gem_get_pages(struct drm_gem_object *obj);
void drm_gem_put_pages(struct drm_gem_object *obj, struct page **pages, bool dirty, bool accessed);
void drm_gem_private_object_fini(struct drm_gem_object *obj);
void drm_gem_object_release(struct drm_gem_object *obj);
void drm_gem_free_mmap_offset(struct drm_gem_object *obj);
int drm_gem_create_mmap_offset_size(struct drm_gem_object *obj, size_t size);
int drm_gem_create_mmap_offset(struct drm_gem_object *obj);
void drm_gem_object_free(struct kref *ref);
static inline void drm_gem_object_get(struct drm_gem_object *obj)
{
    kref_get(&obj->refcount);
}
static inline void __drm_gem_object_put(struct drm_gem_object *obj)
{
    kref_put(&obj->refcount, drm_gem_object_free);
}
static inline void drm_gem_object_put(struct drm_gem_object *obj)
{
    if (obj) __drm_gem_object_put(obj);
}
void drm_gem_vm_open(struct vm_area_struct *vma);
void drm_gem_vm_close(struct vm_area_struct *vma);
int drm_gem_mmap_obj(struct drm_gem_object *obj, unsigned long obj_size,
                     struct vm_area_struct *vma);
int drm_gem_handle_create(struct drm_file *file, struct drm_gem_object *obj, uint32_t *handle);
int drm_gem_handle_delete(struct drm_file *file, uint32_t handle);
struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, uint32_t handle);
#endif
