/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_drv.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_mode.h>
#include <drm/drm_prime.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

/** @brief Acquire one use of the page table under the object's reservation lock. */
int drm_gem_shmem_pin_locked(struct drm_gem_shmem_object *shmem)
{
    struct drm_gem_object *obj = &shmem->base;
    if (shmem->madv < 0) return -EFAULT;
    if (shmem->pages_use_count == UINT32_MAX) return -EOVERFLOW;
    if (!shmem->pages_use_count) {
        struct page **pages;
        if (obj->import_attach) {
            size_t count = obj->size >> PAGE_SHIFT;
            if (count > INT32_MAX) return -EOVERFLOW;
            pages = kcalloc(count, sizeof(*pages), GFP_KERNEL);
            if (!pages) return -ENOMEM;
            int ret = drm_prime_sg_to_page_array(shmem->sgt, pages, count);
            if (ret || !pages[count - 1]) {
                kfree(pages);
                return ret ? ret : -EINVAL;
            }
        } else {
            pages = drm_gem_get_pages(obj);
            if (IS_ERR(pages)) return PTR_ERR(pages);
        }
        shmem->pages = pages;
    }
    ++shmem->pages_use_count;
    return 0;
}
EXPORT_SYMBOL(drm_gem_shmem_pin_locked);

void drm_gem_shmem_put_pages(struct drm_gem_shmem_object *shmem)
{
    if (!shmem->pages_use_count || --shmem->pages_use_count) return;
    if (shmem->base.import_attach)
        kfree(shmem->pages);
    else
        drm_gem_put_pages(&shmem->base, shmem->pages, shmem->pages_mark_dirty_on_put,
                          shmem->pages_mark_accessed_on_put);
    shmem->pages = NULL;
}
EXPORT_SYMBOL(drm_gem_shmem_put_pages);

void drm_gem_shmem_unpin_locked(struct drm_gem_shmem_object *shmem)
{
    drm_gem_shmem_put_pages(shmem);
}
EXPORT_SYMBOL(drm_gem_shmem_unpin_locked);

int drm_gem_shmem_pin(struct drm_gem_shmem_object *shmem)
{
    int ret = dma_resv_lock_interruptible(shmem->base.resv, NULL);
    if (ret) return ret;
    ret = drm_gem_shmem_pin_locked(shmem);
    dma_resv_unlock(shmem->base.resv);
    return ret;
}
EXPORT_SYMBOL(drm_gem_shmem_pin);

void drm_gem_shmem_unpin(struct drm_gem_shmem_object *shmem)
{
    dma_resv_lock(shmem->base.resv, NULL);
    drm_gem_shmem_unpin_locked(shmem);
    dma_resv_unlock(shmem->base.resv);
}
EXPORT_SYMBOL(drm_gem_shmem_unpin);

int drm_gem_shmem_madvise(struct drm_gem_shmem_object *shmem, int madv)
{
    if (shmem->madv >= 0) shmem->madv = madv;
    return shmem->madv >= 0;
}
EXPORT_SYMBOL(drm_gem_shmem_madvise);

/** @brief Share one kernel virtual mapping across nested users of a shmem object. */
int drm_gem_shmem_vmap(struct drm_gem_shmem_object *shmem, struct iosys_map *map)
{
    if (!shmem->vmap_use_count) {
        int ret = drm_gem_shmem_pin_locked(shmem);
        if (ret) return ret;
        if ((shmem->base.size >> PAGE_SHIFT) <= UINT32_MAX)
            shmem->vaddr = vmap(shmem->pages, shmem->base.size >> PAGE_SHIFT, VM_MAP, PAGE_KERNEL);
        if (!shmem->vaddr) {
            drm_gem_shmem_put_pages(shmem);
            return -ENOMEM;
        }
    }
    ++shmem->vmap_use_count;
    iosys_map_set_vaddr(map, shmem->vaddr);
    return 0;
}
EXPORT_SYMBOL(drm_gem_shmem_vmap);

void drm_gem_shmem_vunmap(struct drm_gem_shmem_object *shmem, struct iosys_map *map)
{
    iosys_map_clear(map);
    if (!shmem->vmap_use_count || --shmem->vmap_use_count) return;
    vunmap(shmem->vaddr);
    shmem->vaddr = NULL;
    drm_gem_shmem_put_pages(shmem);
}
EXPORT_SYMBOL(drm_gem_shmem_vunmap);

struct sg_table *drm_gem_shmem_get_sg_table(struct drm_gem_shmem_object *shmem)
{
    struct drm_gem_object *obj = &shmem->base;
    if (!shmem->pages || (obj->size >> PAGE_SHIFT) > UINT32_MAX) return ERR_PTR(-EINVAL);
    return drm_prime_pages_to_sg(obj->dev, shmem->pages, obj->size >> PAGE_SHIFT);
}
EXPORT_SYMBOL_GPL(drm_gem_shmem_get_sg_table);

/** @brief Cache one bidirectional attachment for the lifetime of the native pages. */
struct sg_table *drm_gem_shmem_get_pages_sgt(struct drm_gem_shmem_object *shmem)
{
    if (shmem->sgt) return shmem->sgt;
    int ret = drm_gem_shmem_pin_locked(shmem);
    if (ret) return ERR_PTR(ret);
    struct sg_table *sgt = drm_gem_shmem_get_sg_table(shmem);
    if (IS_ERR(sgt)) {
        drm_gem_shmem_put_pages(shmem);
        return sgt;
    }
    ret = dma_map_sgtable(shmem->base.dev->dev, sgt, DMA_BIDIRECTIONAL, 0);
    if (ret) {
        sg_free_table(sgt);
        kfree(sgt);
        drm_gem_shmem_put_pages(shmem);
        return ERR_PTR(ret);
    }
    shmem->sgt = sgt;
    return sgt;
}
EXPORT_SYMBOL_GPL(drm_gem_shmem_get_pages_sgt);

static vm_fault_t shmem_fault(struct vm_fault *vmf)
{
    struct drm_gem_object *obj = vmf->vma->vm_private_data;
    struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);
    if (vmf->pgoff >= (obj->size >> PAGE_SHIFT) || !shmem->pages || shmem->madv < 0)
        return VM_FAULT_SIGBUS;
    return vmf_insert_page(vmf->vma, vmf->address, shmem->pages[vmf->pgoff]);
}

static void shmem_vm_open(struct vm_area_struct *vma)
{
    struct drm_gem_object *obj = vma->vm_private_data;
    drm_gem_vm_open(vma);
    drm_gem_shmem_pin(to_drm_gem_shmem_obj(obj));
}

static void shmem_vm_close(struct vm_area_struct *vma)
{
    struct drm_gem_object *obj = vma->vm_private_data;
    drm_gem_shmem_unpin(to_drm_gem_shmem_obj(obj));
    drm_gem_vm_close(vma);
}

const struct vm_operations_struct drm_gem_shmem_vm_ops = {
    .open = shmem_vm_open, .close = shmem_vm_close, .fault = shmem_fault,
};
EXPORT_SYMBOL_GPL(drm_gem_shmem_vm_ops);

int drm_gem_shmem_mmap(struct drm_gem_shmem_object *shmem, struct vm_area_struct *vma)
{
    int ret = drm_gem_shmem_pin(shmem);
    if (ret) return ret;
    vma->vm_pgoff -= drm_vma_node_start(&shmem->base.vma_node);
    vm_flags_clear(vma, VM_PFNMAP);
    vm_flags_set(vma, VM_MIXEDMAP | VM_DONTEXPAND | VM_DONTDUMP);
    return 0;
}
EXPORT_SYMBOL_GPL(drm_gem_shmem_mmap);

void drm_gem_shmem_free(struct drm_gem_shmem_object *shmem)
{
    struct drm_gem_object *obj = &shmem->base;
    if (shmem->vaddr) vunmap(shmem->vaddr);
    if (shmem->sgt && !obj->import_attach) {
        dma_unmap_sgtable(obj->dev->dev, shmem->sgt, DMA_BIDIRECTIONAL, 0);
        sg_free_table(shmem->sgt);
        kfree(shmem->sgt);
    }
    if (shmem->pages) {
        shmem->pages_use_count = 1;
        drm_gem_shmem_put_pages(shmem);
    }
    if (obj->import_attach) drm_prime_gem_destroy(obj, shmem->sgt);
    drm_gem_object_release(obj);
    kfree(shmem);
}
EXPORT_SYMBOL_GPL(drm_gem_shmem_free);

static const struct drm_gem_object_funcs shmem_funcs = {
    .free = drm_gem_shmem_object_free,
    .pin = drm_gem_shmem_object_pin, .unpin = drm_gem_shmem_object_unpin,
    .get_sg_table = drm_gem_shmem_object_get_sg_table,
    .vmap = drm_gem_shmem_object_vmap, .vunmap = drm_gem_shmem_object_vunmap,
    .mmap = drm_gem_shmem_object_mmap, .vm_ops = &drm_gem_shmem_vm_ops,
};

static struct drm_gem_shmem_object *shmem_create(struct drm_device *dev, size_t size, bool imported)
{
    if (!size || !PAGE_ALIGN(size)) return ERR_PTR(-EINVAL);
    size = PAGE_ALIGN(size);
    struct drm_gem_shmem_object *shmem;
    if (dev->driver->gem_create_object) {
        struct drm_gem_object *obj = dev->driver->gem_create_object(dev, size);
        if (IS_ERR(obj)) return ERR_CAST(obj);
        if (!obj) return ERR_PTR(-ENOMEM);
        shmem = to_drm_gem_shmem_obj(obj);
    } else {
        shmem = kzalloc(sizeof(*shmem), GFP_KERNEL);
        if (!shmem) return ERR_PTR(-ENOMEM);
    }
    struct drm_gem_object *obj = &shmem->base;
    if (!obj->funcs) obj->funcs = &shmem_funcs;
    INIT_LIST_HEAD(&shmem->madv_list);
    if (imported) {
        drm_gem_private_object_init(dev, obj, size);
    } else {
        int ret = drm_gem_object_init(dev, obj, size);
        if (ret) {
            kfree(shmem);
            return ERR_PTR(ret);
        }
    }
    int ret = drm_gem_create_mmap_offset(obj);
    if (ret) {
        drm_gem_object_put(obj);
        return ERR_PTR(ret);
    }
    return shmem;
}

struct drm_gem_shmem_object *drm_gem_shmem_create(struct drm_device *dev, size_t size)
{
    return shmem_create(dev, size, false);
}
EXPORT_SYMBOL_GPL(drm_gem_shmem_create);

struct drm_gem_object *drm_gem_shmem_prime_import_sg_table(struct drm_device *dev,
                                  struct dma_buf_attachment *attach, struct sg_table *sgt)
{
    struct drm_gem_shmem_object *shmem = shmem_create(dev, attach->dmabuf->size, true);
    if (IS_ERR(shmem)) return ERR_CAST(shmem);
    shmem->sgt = sgt;
    return &shmem->base;
}
EXPORT_SYMBOL_GPL(drm_gem_shmem_prime_import_sg_table);

int drm_gem_shmem_dumb_create(struct drm_file *file, struct drm_device *dev,
                               struct drm_mode_create_dumb *args)
{
    u64 pitch = ((u64)args->width * args->bpp + 7) >> 3;
    if (pitch > UINT32_MAX) return -EINVAL;
    if (pitch > args->pitch) args->pitch = pitch;
    u64 size = (u64)args->pitch * args->height;
    if (size > args->size) args->size = size;
    struct drm_gem_shmem_object *shmem = drm_gem_shmem_create(dev, args->size);
    if (IS_ERR(shmem)) return PTR_ERR(shmem);
    int ret = drm_gem_handle_create(file, &shmem->base, &args->handle);
    drm_gem_object_put(&shmem->base);
    return ret;
}
EXPORT_SYMBOL_GPL(drm_gem_shmem_dumb_create);
