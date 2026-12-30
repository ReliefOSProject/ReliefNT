/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_prime.h>
#include <linux/dma-mapping.h>
#include <linux/export.h>
#include <linux/fcntl.h>
#include <linux/mm.h>
#include <linux/slab.h>

unsigned long drm_prime_get_contiguous_size(struct sg_table *sgt)
{
    unsigned long size = 0;
    struct scatterlist *sg;
    unsigned int i;
    for_each_sgtable_dma_sg(sgt, sg, i) {
        if (sg_dma_address(sg) != sg_dma_address(sgt->sgl) + size) break;
        size += sg_dma_len(sg);
    }
    return size;
}
EXPORT_SYMBOL(drm_prime_get_contiguous_size);

/** @brief Describe page-backed storage without giving the caller page ownership. */
struct sg_table *drm_prime_pages_to_sg(struct drm_device *dev, struct page **pages,
                                       unsigned int nr_pages)
{
    if (!dev || !nr_pages) return ERR_PTR(-EINVAL);
    struct sg_table *sgt = kmalloc(sizeof(*sgt), GFP_KERNEL);
    if (!sgt) return ERR_PTR(-ENOMEM);
    int rc = sg_alloc_table_from_pages(sgt, pages, nr_pages, 0, nr_pages * PAGE_SIZE, GFP_KERNEL);
    if (!rc) return sgt;
    kfree(sgt);
    return ERR_PTR(rc);
}
EXPORT_SYMBOL(drm_prime_pages_to_sg);

/** @brief Recover borrowed struct page pointers, including coalesced independent runs. */
int drm_prime_sg_to_page_array(struct sg_table *sgt, struct page **pages, int max_pages)
{
    if (!sgt || !pages || max_pages < 0) return -EINVAL;
    struct scatterlist *sg;
    unsigned int i;
    int at = 0;
    for_each_sgtable_sg(sgt, sg, i) {
        unsigned int count = ((uint64_t)sg->offset + sg->length + PAGE_SIZE - 1) >> PAGE_SHIFT;
        if (count > (unsigned int)(max_pages - at)) return -1;
        struct page *first = sg_page(sg);
        if (!first || (!sg->page_list && count > 1 && (!first->head ||
            !page_range_valid(first, sg->offset, sg->length)))) return -EOPNOTSUPP;
        for (unsigned int j = 0; j < count; ++j)
            pages[at++] = sg->page_list ? sg->page_list[j] : nth_page(first, j);
    }
    return 0;
}
EXPORT_SYMBOL(drm_prime_sg_to_page_array);

int drm_prime_sg_to_dma_addr_array(struct sg_table *sgt, dma_addr_t *addrs, int max_pages)
{
    if (!sgt || !addrs || max_pages < 0) return -EINVAL;
    struct scatterlist *sg;
    unsigned int i;
    int at = 0;
    for_each_sgtable_dma_sg(sgt, sg, i) {
        for (uint64_t offset = 0; offset < sg_dma_len(sg); offset += PAGE_SIZE) {
            if (at == max_pages) return -1;
            addrs[at++] = sg_dma_address(sg) + offset;
        }
    }
    return 0;
}
EXPORT_SYMBOL(drm_prime_sg_to_dma_addr_array);

/** @brief Build a fresh mapping for this importer, never copy a foreign bus address. */
struct sg_table *drm_gem_map_dma_buf(struct dma_buf_attachment *attach,
                                          enum dma_data_direction dir)
{
    struct drm_gem_object *obj = attach->dmabuf->priv;
    if (!obj || !obj->funcs->get_sg_table) return ERR_PTR(-EOPNOTSUPP);
    struct sg_table *sgt = obj->funcs->get_sg_table(obj);
    if (IS_ERR_OR_NULL(sgt)) return sgt ? sgt : ERR_PTR(-ENOMEM);
    int ret = dma_map_sgtable(attach->dev, sgt, dir, 0);
    if (!ret) return sgt;
    sg_free_table(sgt);
    kfree(sgt);
    return ERR_PTR(ret);
}

EXPORT_SYMBOL(drm_gem_map_dma_buf);

void drm_gem_unmap_dma_buf(struct dma_buf_attachment *attach, struct sg_table *sgt,
                                enum dma_data_direction dir)
{
    dma_unmap_sgtable(attach->dev, sgt, dir, 0);
    sg_free_table(sgt);
    kfree(sgt);
}

EXPORT_SYMBOL(drm_gem_unmap_dma_buf);

int drm_gem_map_attach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
    (void)attach;
    struct drm_gem_object *obj = buf->priv;
    if (!obj) return -EOPNOTSUPP;
    if (!obj->funcs->pin) return 0;
    int ret = dma_resv_lock(obj->resv, NULL);
    if (ret) return ret;
    ret = obj->funcs->pin(obj);
    dma_resv_unlock(obj->resv);
    return ret;
}

EXPORT_SYMBOL(drm_gem_map_attach);

void drm_gem_map_detach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
    (void)attach;
    struct drm_gem_object *obj = buf->priv;
    if (!obj->funcs->unpin) return;
    dma_resv_lock(obj->resv, NULL);
    obj->funcs->unpin(obj);
    dma_resv_unlock(obj->resv);
}

EXPORT_SYMBOL(drm_gem_map_detach);

int drm_gem_dmabuf_vmap(struct dma_buf *buf, struct iosys_map *map)
{
    struct drm_gem_object *obj = buf->priv;
    if (!obj->funcs->vmap) return -EOPNOTSUPP;
    return obj->funcs->vmap(obj, map);
}
EXPORT_SYMBOL(drm_gem_dmabuf_vmap);

void drm_gem_dmabuf_vunmap(struct dma_buf *buf, struct iosys_map *map)
{
    struct drm_gem_object *obj = buf->priv;
    if (obj->funcs->vunmap) obj->funcs->vunmap(obj, map);
}
EXPORT_SYMBOL(drm_gem_dmabuf_vunmap);

/** @brief Translate an exported byte range to the GEM offset space. */
int drm_gem_prime_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    if (!(vma->vm_flags & VM_MAYSHARE)) return -EINVAL;
    if (vma->vm_flags & VM_EXEC) return -EACCES;
    if (vma->vm_pgoff > (obj->size >> PAGE_SHIFT) ||
        vma_pages(vma) > (obj->size >> PAGE_SHIFT) - vma->vm_pgoff) return -EINVAL;
    vm_flags_clear(vma, VM_MAYEXEC);
    vma->vm_pgoff += drm_vma_node_start(&obj->vma_node);
    return drm_gem_mmap_obj(obj, obj->size, vma);
}
EXPORT_SYMBOL(drm_gem_prime_mmap);

int drm_gem_dmabuf_mmap(struct dma_buf *buf, struct vm_area_struct *vma)
{
    return drm_gem_prime_mmap(buf->priv, vma);
}
EXPORT_SYMBOL(drm_gem_dmabuf_mmap);

/** @brief Hold both the GEM allocation and its provider through the final fd or mapping. */
struct dma_buf *drm_gem_dmabuf_export(struct drm_device *dev, struct dma_buf_export_info *info)
{
    struct dma_buf *buf = dma_buf_export(info);
    if (IS_ERR(buf)) return buf;
    drm_dev_get(dev);
    drm_gem_object_get(info->priv);
    buf->file->f_mapping = dev->anon_inode->i_mapping;
    return buf;
}
EXPORT_SYMBOL(drm_gem_dmabuf_export);

void drm_gem_dmabuf_release(struct dma_buf *buf)
{
    struct drm_gem_object *obj = buf->priv;
    struct drm_device *dev = obj->dev;
    mutex_lock(&dev->object_name_lock);
    if (obj->dma_buf == buf) obj->dma_buf = NULL;
    mutex_unlock(&dev->object_name_lock);
    drm_gem_object_put(obj);
    drm_dev_put(dev);
}
EXPORT_SYMBOL(drm_gem_dmabuf_release);

static const struct dma_buf_ops drm_gem_prime_dmabuf_ops = {
    .attach = drm_gem_map_attach, .detach = drm_gem_map_detach,
    .map_dma_buf = drm_gem_map_dma_buf, .unmap_dma_buf = drm_gem_unmap_dma_buf,
    .mmap = drm_gem_dmabuf_mmap, .vmap = drm_gem_dmabuf_vmap, .vunmap = drm_gem_dmabuf_vunmap,
    .release = drm_gem_dmabuf_release,
};

struct dma_buf *drm_gem_prime_export(struct drm_gem_object *obj, int flags)
{
    const struct drm_driver *driver = obj->dev->driver;
    struct dma_buf_export_info info = {
        .exp_name = driver->name, .owner = driver->fops->owner, .ops = &drm_gem_prime_dmabuf_ops,
        .size = obj->size, .flags = flags, .resv = obj->resv, .priv = obj,
    };
    return drm_gem_dmabuf_export(obj->dev, &info);
}
EXPORT_SYMBOL(drm_gem_prime_export);

/** @brief Release the mapping, device pin and original DMA-BUF in dependency order. */
void drm_prime_gem_destroy(struct drm_gem_object *obj, struct sg_table *sgt)
{
    struct dma_buf_attachment *attach = obj->import_attach;
    if (!attach) return;
    struct dma_buf *buf = attach->dmabuf;
    obj->import_attach = NULL;
    if (sgt) dma_buf_unmap_attachment_unlocked(attach, sgt, DMA_BIDIRECTIONAL);
    dma_buf_detach(buf, attach);
    dma_buf_put(buf);
}
EXPORT_SYMBOL(drm_prime_gem_destroy);

/** @brief Reuse a local GEM object or give another device its own mapped wrapper.
 * The caller owns the returned reference. An unsupported private surface
 * cannot be interpreted as a generic GEM allocation.
 */
struct drm_gem_object *drm_gem_prime_import_dev(struct drm_device *dev, struct dma_buf *buf,
                                                struct device *attach_dev)
{
    if (!dev || !buf || !buf->file || !attach_dev) return ERR_PTR(-EINVAL);
    if (buf->ops == &drm_gem_prime_dmabuf_ops) {
        struct drm_gem_object *source = buf->priv;
        if (source->dev == dev) {
            drm_gem_object_get(source);
            return source;
        }
    }
    if (!dev->driver->gem_prime_import_sg_table) return ERR_PTR(-EOPNOTSUPP);
    if (!get_file(buf->file)) return ERR_PTR(-ENOMEM);
    struct dma_buf_attachment *attach = dma_buf_attach(buf, attach_dev);
    if (IS_ERR(attach)) {
        dma_buf_put(buf);
        return ERR_PTR(PTR_ERR(attach));
    }
    struct sg_table *sgt = dma_buf_map_attachment_unlocked(attach, DMA_BIDIRECTIONAL);
    struct drm_gem_object *obj;
    if (IS_ERR(sgt)) {
        obj = ERR_PTR(PTR_ERR(sgt));
        goto detach;
    }
    obj = dev->driver->gem_prime_import_sg_table(dev, attach, sgt);
    if (!IS_ERR_OR_NULL(obj)) {
        obj->import_attach = attach;
        obj->resv = buf->resv;
        return obj;
    }
    if (!obj) obj = ERR_PTR(-ENOMEM);
    dma_buf_unmap_attachment_unlocked(attach, sgt, DMA_BIDIRECTIONAL);
detach:
    dma_buf_detach(buf, attach);
    dma_buf_put(buf);
    return obj;
}
EXPORT_SYMBOL(drm_gem_prime_import_dev);

struct drm_gem_object *drm_gem_prime_import(struct drm_device *dev, struct dma_buf *buf)
{
    return drm_gem_prime_import_dev(dev, buf, dev->dev);
}
EXPORT_SYMBOL(drm_gem_prime_import);

/** @brief Re-export the original attachment or reuse the local GEM export. */
struct dma_buf *drm_gem_prime_handle_to_dmabuf(struct drm_device *dev, struct drm_file *file,
                                               u32 handle, u32 flags)
{
    struct drm_gem_object *obj = drm_gem_object_lookup(file, handle);
    if (!obj) return ERR_PTR(-ENOENT);
    struct dma_buf *buf;
    mutex_lock(&dev->object_name_lock);
    if (obj->import_attach) {
        buf = obj->import_attach->dmabuf;
        get_dma_buf(buf);
    } else if (obj->dma_buf && get_file(obj->dma_buf->file)) {
        buf = obj->dma_buf;
    } else {
        buf = obj->funcs->export ? obj->funcs->export(obj, flags) : drm_gem_prime_export(obj, flags);
        if (!IS_ERR(buf)) obj->dma_buf = buf;
    }
    mutex_unlock(&dev->object_name_lock);
    drm_gem_object_put(obj);
    return buf;
}
EXPORT_SYMBOL(drm_gem_prime_handle_to_dmabuf);

int drm_gem_prime_handle_to_fd(struct drm_device *dev, struct drm_file *file,
                                u32 handle, u32 flags, int *prime_fd)
{
    struct dma_buf *buf = drm_gem_prime_handle_to_dmabuf(dev, file, handle, flags & O_RDWR);
    if (IS_ERR(buf)) return PTR_ERR(buf);
    int fd = dma_buf_fd(buf, flags);
    if (fd < 0) {
        dma_buf_put(buf);
        return fd;
    }
    *prime_fd = fd;
    return 0;
}
EXPORT_SYMBOL(drm_gem_prime_handle_to_fd);

/** @brief Return this file's existing PRIME handle or import one reference. */
int drm_gem_prime_fd_to_handle(struct drm_device *dev, struct drm_file *file, int fd, u32 *handle)
{
    struct dma_buf *buf = dma_buf_get(fd);
    if (IS_ERR(buf)) return PTR_ERR(buf);
    int ret = 0;
    if (!drm_gem_find_dma_buf(file, buf, handle)) {
        struct drm_gem_object *obj = dev->driver->gem_prime_import ?
            dev->driver->gem_prime_import(dev, buf) : drm_gem_prime_import(dev, buf);
        if (IS_ERR(obj)) {
            ret = PTR_ERR(obj);
        } else {
            ret = drm_gem_handle_import(file, obj, handle);
            drm_gem_object_put(obj);
        }
    }
    dma_buf_put(buf);
    return ret;
}
EXPORT_SYMBOL(drm_gem_prime_fd_to_handle);

int drm_prime_handle_to_fd_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_prime_handle *arg = data;
    if (arg->flags & ~(O_RDWR | O_CLOEXEC)) return -EINVAL;
    if (dev->driver->prime_handle_to_fd)
        return dev->driver->prime_handle_to_fd(dev, file, arg->handle, arg->flags, &arg->fd);
    return drm_gem_prime_handle_to_fd(dev, file, arg->handle, arg->flags, &arg->fd);
}

int drm_prime_fd_to_handle_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_prime_handle *arg = data;
    if (dev->driver->prime_fd_to_handle)
        return dev->driver->prime_fd_to_handle(dev, file, arg->fd, &arg->handle);
    return drm_gem_prime_fd_to_handle(dev, file, arg->fd, &arg->handle);
}
