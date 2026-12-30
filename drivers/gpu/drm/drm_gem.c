/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>

/** @brief Initialize a GEM base in driver-owned storage. */
void drm_gem_private_object_init(struct drm_device *dev, struct drm_gem_object *obj, size_t size)
{
    obj->dev = dev;
    obj->filp = NULL;
    obj->size = size;
    kref_init(&obj->refcount);
    obj->handle_count = 0;
    obj->name = 0;
    dma_resv_init(&obj->_resv);
    if (!obj->resv) obj->resv = &obj->_resv;
    drm_vma_node_reset(&obj->vma_node);
    INIT_LIST_HEAD(&obj->lru_node);
}
EXPORT_SYMBOL(drm_gem_private_object_init);

/** @brief Initialize a GEM object with shmem backing and no resident pages. */
int drm_gem_object_init(struct drm_device *dev, struct drm_gem_object *obj, size_t size)
{
    if (!size || (size & ~PAGE_MASK)) return -EINVAL;
    drm_gem_private_object_init(dev, obj, size);
    struct file *file = shmem_file_setup("drm mm object", size, VM_NORESERVE);
    if (IS_ERR(file)) {
        drm_gem_private_object_fini(obj);
        return PTR_ERR(file);
    }
    obj->filp = file;
    return 0;
}
EXPORT_SYMBOL(drm_gem_object_init);

/** @brief Pin the complete page array, unwinding a partially populated array on error. */
struct page **drm_gem_get_pages(struct drm_gem_object *obj)
{
    if (!obj->filp) return ERR_PTR(-EINVAL);
    size_t count = obj->size >> PAGE_SHIFT;
    struct page **pages = kvcalloc(count, sizeof(*pages), GFP_KERNEL);
    if (!pages) return ERR_PTR(-ENOMEM);
    for (size_t i = 0; i < count; ++i) {
        struct page *page = shmem_read_mapping_page(obj->filp->f_mapping, i);
        if (IS_ERR(page)) {
            while (i) put_page(pages[--i]);
            kvfree(pages);
            return ERR_CAST(page);
        }
        pages[i] = page;
    }
    return pages;
}
EXPORT_SYMBOL(drm_gem_get_pages);

/** @brief Return backing pages to the shmem cache, preserving dirty and access state. */
void drm_gem_put_pages(struct drm_gem_object *obj, struct page **pages, bool dirty, bool accessed)
{
    for (size_t i = 0; i < (obj->size >> PAGE_SHIFT); ++i) {
        if (dirty) set_page_dirty(pages[i]);
        if (accessed) mark_page_accessed(pages[i]);
        put_page(pages[i]);
    }
    kvfree(pages);
}
EXPORT_SYMBOL(drm_gem_put_pages);

void drm_gem_private_object_fini(struct drm_gem_object *obj)
{
    dma_resv_fini(&obj->_resv);
}
EXPORT_SYMBOL(drm_gem_private_object_fini);

void drm_gem_free_mmap_offset(struct drm_gem_object *obj)
{
    drm_vma_offset_remove(obj->dev->vma_offset_manager, &obj->vma_node);
}
EXPORT_SYMBOL(drm_gem_free_mmap_offset);

int drm_gem_create_mmap_offset_size(struct drm_gem_object *obj, size_t size)
{
    return drm_vma_offset_add(obj->dev->vma_offset_manager, &obj->vma_node, size >> PAGE_SHIFT);
}
EXPORT_SYMBOL(drm_gem_create_mmap_offset_size);

int drm_gem_create_mmap_offset(struct drm_gem_object *obj)
{
    return drm_gem_create_mmap_offset_size(obj, obj->size);
}
EXPORT_SYMBOL(drm_gem_create_mmap_offset);

void drm_gem_object_release(struct drm_gem_object *obj)
{
    if (obj->filp) {
        fput(obj->filp);
        obj->filp = NULL;
    }
    drm_gem_private_object_fini(obj);
    drm_gem_free_mmap_offset(obj);
}
EXPORT_SYMBOL(drm_gem_object_release);

void drm_gem_object_free(struct kref *ref)
{
    struct drm_gem_object *obj = container_of(ref, struct drm_gem_object, refcount);
    obj->funcs->free(obj);
}
EXPORT_SYMBOL(drm_gem_object_free);

/** @brief Resolve a file-local handle and pin the object before dropping table_lock. */
struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, u32 handle)
{
    spin_lock(&file->table_lock);
    struct drm_gem_object *obj = idr_find(&file->object_idr, handle);
    if (obj) drm_gem_object_get(obj);
    spin_unlock(&file->table_lock);
    return obj;
}
EXPORT_SYMBOL(drm_gem_object_lookup);

bool drm_gem_find_dma_buf(struct drm_file *file, struct dma_buf *buf, u32 *handle)
{
    struct drm_gem_object *obj;
    int id;
    spin_lock(&file->table_lock);
    idr_for_each_entry(&file->object_idr, obj, id) {
        if (obj->dma_buf == buf || (obj->import_attach && obj->import_attach->dmabuf == buf)) {
            *handle = id;
            break;
        }
    }
    spin_unlock(&file->table_lock);
    return !!obj;
}

/* A single reference is shared by all file handles of this object. */
static void drop_handle(struct drm_gem_object *obj)
{
    mutex_lock(&obj->dev->object_name_lock);
    bool last = !--obj->handle_count;
    if (last && obj->name) {
        idr_remove(&obj->dev->object_name_idr, obj->name);
        obj->name = 0;
    }
    mutex_unlock(&obj->dev->object_name_lock);
    if (last) drm_gem_object_put(obj);
}

/* Transfer object_name_lock to the handle allocator. GEM_OPEN must acquire
 * a handle reference before another thread can retire the object's name. */
static int drm_gem_handle_create_tail(struct drm_file *file, struct drm_gem_object *obj,
                                      u32 *handle, bool reuse)
{
    struct drm_device *dev = obj->dev;
    spin_lock(&file->table_lock);
    if (reuse) {
        int id;
        struct drm_gem_object *entry;
        idr_for_each_entry(&file->object_idr, entry, id) {
            if (entry == obj) {
                *handle = id;
                spin_unlock(&file->table_lock);
                mutex_unlock(&dev->object_name_lock);
                return 0;
            }
        }
    }
    /* Reserve an invisible ID until both VMA authorization and open succeed. */
    int id = idr_alloc(&file->object_idr, NULL, 1, 0, GFP_NOWAIT);
    if (id >= 0 && !obj->handle_count++) drm_gem_object_get(obj);
    spin_unlock(&file->table_lock);
    mutex_unlock(&dev->object_name_lock);
    if (id < 0) return id;

    int ret = drm_vma_node_allow(&obj->vma_node, file);
    if (!ret && obj->funcs->open) {
        ret = obj->funcs->open(obj, file);
        if (ret) drm_vma_node_revoke(&obj->vma_node, file);
    }
    spin_lock(&file->table_lock);
    if (ret) idr_remove(&file->object_idr, id);
    else idr_replace(&file->object_idr, obj, id);
    spin_unlock(&file->table_lock);
    if (ret) {
        drop_handle(obj);
        return ret;
    }
    *handle = id;
    return 0;
}

int drm_gem_handle_create(struct drm_file *file, struct drm_gem_object *obj, u32 *handle)
{
    if (!file || !obj || obj->dev != file->minor->dev || !handle ||
        !obj->funcs || !obj->funcs->free)
        return -EINVAL;
    mutex_lock(&obj->dev->object_name_lock);
    return drm_gem_handle_create_tail(file, obj, handle, false);
}
EXPORT_SYMBOL(drm_gem_handle_create);

int drm_gem_handle_import(struct drm_file *file, struct drm_gem_object *obj, u32 *handle)
{
    if (!obj || obj->dev != file->minor->dev) return -EINVAL;
    mutex_lock(&obj->dev->object_name_lock);
    return drm_gem_handle_create_tail(file, obj, handle, true);
}

static void close_handle(struct drm_file *file, struct drm_gem_object *obj)
{
    if (obj->funcs->close) obj->funcs->close(obj, file);
    drm_vma_node_revoke(&obj->vma_node, file);
    drop_handle(obj);
}

int drm_gem_handle_delete(struct drm_file *file, u32 handle)
{
    spin_lock(&file->table_lock);
    struct drm_gem_object *obj = idr_replace(&file->object_idr, NULL, handle);
    spin_unlock(&file->table_lock);
    if (IS_ERR_OR_NULL(obj)) return -EINVAL;
    close_handle(file, obj);
    spin_lock(&file->table_lock);
    idr_remove(&file->object_idr, handle);
    spin_unlock(&file->table_lock);
    return 0;
}
EXPORT_SYMBOL(drm_gem_handle_delete);

void drm_gem_release(struct drm_file *file)
{
    int id;
    struct drm_gem_object *obj;
    idr_for_each_entry(&file->object_idr, obj, id) close_handle(file, obj);
    idr_destroy(&file->object_idr);
}

int drm_gem_dumb_map_offset(struct drm_file *file, struct drm_device *dev, u32 handle, u64 *offset)
{
    struct drm_gem_object *obj = drm_gem_object_lookup(file, handle);
    if (!obj) return -ENOENT;
    int ret = obj->import_attach || obj->dev != dev ? -EINVAL : drm_gem_create_mmap_offset(obj);
    if (!ret) *offset = drm_vma_node_offset_addr(&obj->vma_node);
    drm_gem_object_put(obj);
    return ret;
}
EXPORT_SYMBOL_GPL(drm_gem_dumb_map_offset);

int drm_gem_close_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_GEM)) return -EOPNOTSUPP;
    return drm_gem_handle_delete(file, ((struct drm_gem_close *)data)->handle);
}

int drm_gem_flink_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_GEM)) return -EOPNOTSUPP;
    struct drm_gem_flink *arg = data;
    struct drm_gem_object *obj = drm_gem_object_lookup(file, arg->handle);
    if (!obj) return -ENOENT;

    mutex_lock(&dev->object_name_lock);
    int name = obj->name;
    if (!obj->handle_count) {
        name = -ENOENT;
    } else if (!name) {
        name = idr_alloc(&dev->object_name_idr, obj, 1, 0, GFP_KERNEL);
        if (name > 0) obj->name = name;
    }
    mutex_unlock(&dev->object_name_lock);
    drm_gem_object_put(obj);
    if (name < 0) return name;
    arg->name = name;
    return 0;
}

int drm_gem_open_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_GEM)) return -EOPNOTSUPP;
    struct drm_gem_open *arg = data;
    mutex_lock(&dev->object_name_lock);
    struct drm_gem_object *obj = idr_find(&dev->object_name_idr, arg->name);
    if (!obj) {
        mutex_unlock(&dev->object_name_lock);
        return -ENOENT;
    }
    size_t size = obj->size;
    int ret = drm_gem_handle_create_tail(file, obj, &arg->handle, false);
    if (!ret) arg->size = size;
    return ret;
}
