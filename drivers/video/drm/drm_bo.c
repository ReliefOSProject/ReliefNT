/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <reliefnt/dma_resv.h>
#include <reliefnt/device_mapping.h>
#ifdef CONFIG_DRM_VIRTIO_GPU
#include "virtio/internal.h"
#endif

#include <drm/drm_mode.h>
#include <drm/drm_prime.h>
#include <linux/errno.h>
#include <reliefnt/heap.h>
#include <reliefnt/lock.h>
#include <reliefnt/mm.h>
#include <reliefnt/sched.h>

#define DRM_BO_PAGE_SIZE 4096ULL
#define DRM_BO_MAX_BYTES (128ULL * 1024ULL * 1024ULL)
#define DRM_BO_GLOBAL_BYTES (256ULL * 1024ULL * 1024ULL)

/* Direct DMA storage, optionally split into managed runs for SG-capable GPUs.
 * A ported driver may instead embed drm_gem_object in its own allocation. */
struct drm_gem_dma_object {
    struct drm_gem_object base;
    uint32_t page_count;
    uint32_t gpu_reservations;
    uint64_t physical;
    struct page **pages;
    uint64_t map_offset;
    struct vg_resource *virtio;
    struct device_mapping_access cpu_access;
    struct drm_gem_dma_object *owner;
    struct sg_table *sgt;
    bool is_dumb;
    struct task_file *prime_description; /* weak; execution owner serializes close */
};

static struct kernel_spinlock drm_bo_lock = KERNEL_SPINLOCK_INIT;
static uint64_t drm_bo_bytes;
static uint64_t drm_bo_next_map_offset = DRM_BO_PAGE_SIZE;

static uint64_t drm_bo_align_size(uint64_t size)
{
    if (!size || size > UINT64_MAX - (DRM_BO_PAGE_SIZE - 1ULL)) return 0;
    return (size + DRM_BO_PAGE_SIZE - 1ULL) & ~(DRM_BO_PAGE_SIZE - 1ULL);
}

static void release_page_runs(struct page **pages, unsigned int count)
{
    for (unsigned int i = 0; i < count;) {
        struct page *head = pages[i];
        i += 1U << compound_order(head);
        put_page(head);
    }
    kfree(pages);
}

/** @brief Fall back to progressively smaller runs without retrying a failed order. */
static struct page **alloc_page_runs(unsigned int count)
{
    struct page **pages = kmalloc_array(count, sizeof(*pages), GFP_KERNEL);
    if (!pages) return NULL;
    unsigned int order = 6;
    for (unsigned int i = 0; i < count;) {
        while ((1U << order) > count - i) --order;
        struct page *head = alloc_pages(GFP_KERNEL | __GFP_COMP | __GFP_NOWARN, order);
        if (!head) {
            if (order) {
                --order;
                continue;
            }
            release_page_runs(pages, i);
            return NULL;
        }
        for (unsigned int j = 0; j < (1U << order); ++j) pages[i++] = nth_page(head, j);
    }
    return pages;
}

static void drm_dma_free(struct drm_gem_object *obj)
{
    struct drm_gem_dma_object *bo = (struct drm_gem_dma_object *)obj;
#ifdef CONFIG_DRM_VIRTIO_GPU
    /* A protocol timeout never frees pages that the device can still DMA. */
    if (bo->virtio && !vg_resource_destroy(bo->virtio)) return;
#endif
    if (obj->import_attach) {
        drm_prime_gem_destroy(obj, bo->sgt);
        kernel_free(bo);
        return;
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&drm_bo_lock, &flags);
    if (drm_bo_bytes >= obj->size) drm_bo_bytes -= obj->size;
    else drm_bo_bytes = 0;
    kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
    if (bo->pages) release_page_runs(bo->pages, bo->page_count);
    else mm_free_pages(bo->physical, bo->page_count);
    kernel_free(bo);
}

static struct sg_table *drm_dma_get_sg_table(struct drm_gem_object *obj)
{
    struct drm_gem_dma_object *bo = (struct drm_gem_dma_object *)obj;
    if (bo->pages) return drm_prime_pages_to_sg(obj->dev, bo->pages, bo->page_count);
    struct sg_table *sgt = kmalloc(sizeof(*sgt), GFP_KERNEL);
    if (!sgt) return ERR_PTR(-ENOMEM);
    int ret = sg_alloc_table(sgt, 1, GFP_KERNEL);
    if (ret) {
        kfree(sgt);
        return ERR_PTR(ret);
    }
    sg_set_buf(sgt->sgl, mm_phys_to_virt(bo->physical), obj->size);
    return sgt;
}

static const struct drm_gem_object_funcs dma_funcs = {
    .free = drm_dma_free, .get_sg_table = drm_dma_get_sg_table,
    .mmap = drm_gem_dma_mmap, .vm_ops = &drm_gem_dma_vm_ops,
};

static struct drm_gem_dma_object *dma_object(const struct drm_gem_object *obj)
{
    return obj && obj->funcs == &dma_funcs ? (struct drm_gem_dma_object *)obj : NULL;
}

/** @brief Match the imported DMA map to the shared backing before publishing a handle.
 * The source DMA-BUF owns its page charge and CPU mappings. The local GEM
 * wrapper owns its own hardware resources and never lends out the source's.
 */
struct drm_gem_object *drm_bo_import(struct drm_device *dev, struct drm_gem_object *source,
                                     struct sg_table *sgt)
{
    struct drm_gem_dma_object *owner = dma_object(source);
    if (!owner || owner->owner || !sgt || !sgt->nents || !sgt->sgl)
        return ERR_PTR(-EINVAL);
    if (sgt->nents > 1 && !dev->driver->supports_sg) return ERR_PTR(-EOPNOTSUPP);
    uint64_t offset = 0;
    struct scatterlist *sg;
    unsigned int i;
    for_each_sgtable_dma_sg(sgt, sg, i) {
        uint64_t length = sg_dma_len(sg);
        if (!length || (length & (PAGE_SIZE - 1)) || length > source->size - offset)
            return ERR_PTR(-EINVAL);
        for (uint64_t j = 0; j < length; j += PAGE_SIZE)
            if (sg_dma_address(sg) + j != drm_bo_page_physical(source, offset + j))
                return ERR_PTR(-EINVAL);
        offset += length;
    }
    if (offset != source->size) return ERR_PTR(-EINVAL);
    struct drm_gem_dma_object *bo = kernel_malloc(sizeof(*bo));
    if (!bo) return ERR_PTR(-ENOMEM);
    *bo = (struct drm_gem_dma_object){
        .base.funcs = &dma_funcs, .base.resv = source->resv,
        .physical = owner->physical, .pages = owner->pages, .page_count = owner->page_count,
        .owner = owner, .sgt = sgt, .is_dumb = owner->is_dumb,
    };
    drm_gem_private_object_init(dev, &bo->base, source->size);
    return &bo->base;
}

static struct drm_gem_dma_object *shared_backing(struct drm_gem_object *obj)
{
    struct drm_gem_dma_object *bo = dma_object(obj);
    return bo && bo->owner ? bo->owner : bo;
}

uint64_t drm_bo_page_physical(const struct drm_gem_object *obj, uint64_t offset)
{
    const struct drm_gem_dma_object *bo = dma_object(obj);
    if (!bo || (offset & (DRM_BO_PAGE_SIZE - 1ULL)) || offset >= obj->size)
        return 0;
    if (bo->pages) return page_to_phys(bo->pages[offset >> PAGE_SHIFT]);
    return bo->physical + offset;
}

struct sg_table *drm_bo_imported_sgt(const struct drm_gem_object *obj)
{
    const struct drm_gem_dma_object *bo = dma_object(obj);
    return bo ? bo->sgt : NULL;
}

uint64_t drm_bo_size(const struct drm_gem_object *obj)
{
    return obj ? obj->size : 0;
}

struct vg_resource *drm_bo_virtio(const struct drm_gem_object *obj)
{
    const struct drm_gem_dma_object *bo = dma_object(obj);
    return bo ? bo->virtio : NULL;
}

void drm_bo_set_virtio(struct drm_gem_object *obj, struct vg_resource *resource)
{
    dma_object(obj)->virtio = resource;
}

uint64_t drm_bo_offset(const struct drm_gem_object *obj)
{
    const struct drm_gem_dma_object *bo = dma_object(obj);
    return bo ? bo->map_offset : 0;
}

/* The weak export cache is serialized by execution ownership. */
struct task_file *drm_bo_prime_description(struct drm_gem_object *obj)
{
    struct drm_gem_dma_object *bo = dma_object(obj);
    return bo ? bo->prime_description : NULL;
}

int drm_bo_prime_bind(struct drm_gem_object *obj, struct task_file *description)
{
    struct drm_gem_dma_object *bo = dma_object(obj);
    if (!bo)
        return -EOPNOTSUPP;
    if (bo->prime_description)
        return -EEXIST;
    bo->prime_description = description;
    return 0;
}

void drm_bo_prime_unbind(struct drm_gem_object *obj, struct task_file *description)
{
    struct drm_gem_dma_object *bo = dma_object(obj);
    if (bo && bo->prime_description == description)
        bo->prime_description = NULL;
}

bool drm_bo_is_dumb(const struct drm_gem_object *obj)
{
    const struct drm_gem_dma_object *bo = dma_object(obj);
    return bo && bo->is_dumb;
}

struct device_mapping_access *drm_bo_mapping_access(struct drm_gem_object *obj)
{
    struct drm_gem_dma_object *bo = shared_backing(obj);
    return bo ? &bo->cpu_access : NULL;
}

int drm_bo_gpu_reserve(struct drm_gem_object *obj)
{
    struct drm_gem_dma_object *bo = shared_backing(obj);
    if (!bo)
        return -EINVAL;
    if (!dma_resv_imports_signaled(obj->resv, DMA_RESV_USAGE_READ))
        return -EAGAIN;
    /* The count additionally covers an unpublished batch and DMA operands
     * quarantined after an error. Only submitted jobs publish a fence. */
    int ret = dma_resv_reserve_fences(obj->resv, 1);
    if (ret) return ret;
    uint64_t flags;
    kernel_spin_lock_irqsave(&drm_bo_lock, &flags);
    if (bo->gpu_reservations == UINT32_MAX)
        ret = -EBUSY;
    else
        ++bo->gpu_reservations;
    kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
    return ret;
}

void drm_bo_gpu_release(struct drm_gem_object *obj)
{
    struct drm_gem_dma_object *bo = shared_backing(obj);
    if (!bo)
        return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&drm_bo_lock, &flags);
    if (bo->gpu_reservations)
        --bo->gpu_reservations;
    kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
}

bool drm_bo_gpu_busy(struct drm_gem_object *obj)
{
    struct drm_gem_dma_object *bo = shared_backing(obj);
    if (!bo)
        return false;
    uint64_t flags;
    kernel_spin_lock_irqsave(&drm_bo_lock, &flags);
    bool busy = bo->gpu_reservations != 0;
    kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
    return busy;
}

static int drm_bo_reserve_bytes(uint64_t size, uint64_t *retained_out)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&drm_bo_lock, &flags);
    if (size > DRM_BO_MAX_BYTES || size > DRM_BO_GLOBAL_BYTES - drm_bo_bytes) {
        if (retained_out) *retained_out = drm_bo_bytes;
        kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
        return -LINUX_ENOMEM;
    }
    drm_bo_bytes += size;
    if (retained_out) *retained_out = drm_bo_bytes;
    kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
    return 0;
}

static uint64_t drm_bo_release_reserved_bytes(uint64_t size)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&drm_bo_lock, &flags);
    if (drm_bo_bytes >= size) drm_bo_bytes -= size;
    else drm_bo_bytes = 0;
    uint64_t retained = drm_bo_bytes;
    kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
    return retained;
}

static void drm_bo_record_failure(struct drm_faildiag_context *diagnostics,
                                 int error, const char *stage,
                                 uint64_t requested, uint64_t aligned,
                                 uint64_t retained, uint32_t page_count)
{
    if (!drm_faildiag_is_enabled()) return;
    const struct drm_faildiag_field fields[] = {
        {"requested", requested},
        {"aligned", aligned},
        {"retained", retained},
        {"pages", page_count},
        {"free_kib", mm_free_memory_kib()},
    };
    drm_faildiag_record(diagnostics, error, stage, fields,
                        sizeof(fields) / sizeof(fields[0]));
}

static int drm_bo_allocate(struct drm_device *dev, uint64_t requested_size,
                           struct drm_faildiag_context *diagnostics, struct drm_gem_object **out)
{
    uint64_t size = drm_bo_align_size(requested_size);
    if (!size || size > DRM_BO_MAX_BYTES)
        return -LINUX_EINVAL;
    uint32_t page_count = (uint32_t)(size / DRM_BO_PAGE_SIZE);
    uint64_t retained = 0;
    int ret = drm_bo_reserve_bytes(size, &retained);
    if (ret < 0) {
        drm_bo_record_failure(diagnostics, ret, "bo.global_bytes",
                              requested_size, size, retained, page_count);
        return ret;
    }

    struct drm_gem_dma_object *bo = kernel_malloc(sizeof(*bo));
    if (!bo) {
        retained = drm_bo_release_reserved_bytes(size);
        drm_bo_record_failure(diagnostics, -LINUX_ENOMEM, "bo.metadata_object",
                              requested_size, size, retained, page_count);
        return -LINUX_ENOMEM;
    }
    uint64_t physical = mm_alloc_pages(page_count);
    struct page **pages = NULL;
    if (!physical && dev && dev->driver && dev->driver->supports_sg && page_count > 1)
        pages = alloc_page_runs(page_count);
    if (!physical && !pages) {
        kernel_free(bo);
        retained = drm_bo_release_reserved_bytes(size);
        drm_bo_record_failure(diagnostics, -LINUX_ENOMEM,
                              "bo.physical_pages", requested_size, size,
                              retained, page_count);
        return -LINUX_ENOMEM;
    }
    *bo = (struct drm_gem_dma_object){
        .base.funcs = &dma_funcs, .page_count = page_count, .physical = physical, .pages = pages,
    };
    drm_gem_private_object_init(dev, &bo->base, size);

    uint64_t flags;
    kernel_spin_lock_irqsave(&drm_bo_lock, &flags);
    if (drm_bo_next_map_offset > (uint64_t)INT64_MAX - size) {
        kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
        drm_gem_object_put(&bo->base);
        return -LINUX_ENOSPC;
    }
    bo->map_offset = drm_bo_next_map_offset;
    drm_bo_next_map_offset += size;
    kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
    *out = &bo->base;
    return 0;
}

int drm_bo_alloc(struct drm_device *dev, uint64_t size, struct drm_gem_object **out)
{
    return drm_bo_allocate(dev, size, NULL, out);
}

int drm_bo_create(struct drm_file *file, struct drm_faildiag_context *diagnostics,
                  uint64_t requested_size, uint32_t *handle_out, uint64_t *map_offset_out)
{
    if (!file || !handle_out || !map_offset_out)
        return -LINUX_EINVAL;
    struct drm_gem_object *bo;
    int ret = drm_bo_allocate(file->device, requested_size, diagnostics, &bo);
    if (ret)
        return ret;
    ret = drm_gem_handle_create(file, bo, handle_out);
    if (!ret) {
        *map_offset_out = drm_bo_offset(bo);
    } else if (ret == -ENOMEM) {
        uint64_t flags;
        kernel_spin_lock_irqsave(&drm_bo_lock, &flags);
        uint64_t retained = drm_bo_bytes - bo->size;
        kernel_spin_unlock_irqrestore(&drm_bo_lock, flags);
        drm_bo_record_failure(diagnostics, ret, "bo.metadata_handle",
                              requested_size, bo->size, retained, bo->size / DRM_BO_PAGE_SIZE);
    }
    drm_gem_object_put(bo);
    return ret;
}

static int drm_bo_create_dumb(struct drm_file *file,
                              struct drm_mode_create_dumb *arg,
                              struct drm_faildiag_context *diagnostics,
                              uint32_t *created_handle_out)
{
    if (!arg) return -LINUX_EFAULT;
    uint32_t width = arg->width;
    uint32_t height = arg->height;
    uint32_t bpp = arg->bpp;
    uint32_t flags = arg->flags;
    arg->handle = 0;
    arg->pitch = 0;
    arg->size = 0;
    if (!width || !height || !bpp || flags || bpp > UINT32_MAX - 8u)
        return -LINUX_EINVAL;
    uint32_t cpp = (bpp + 7u) / 8u;
    if (cpp != 1 && cpp != 2 && cpp != 4) return -LINUX_EINVAL;
    if (width > UINT32_MAX / cpp) return -LINUX_EINVAL;
    uint32_t pitch = width * cpp;
    if (height > UINT32_MAX / pitch) return -LINUX_EINVAL;
    uint64_t bytes = (uint64_t)pitch * height;
    uint64_t size = drm_bo_align_size(bytes);
    if (!size || size > UINT32_MAX) return -LINUX_EINVAL;

    uint32_t handle;
    uint64_t map_offset;
    int ret = drm_bo_create(file, diagnostics, size, &handle, &map_offset);
    if (ret < 0) return ret;
    struct drm_gem_object *bo = drm_gem_object_lookup(file, handle);
    dma_object(bo)->is_dumb = true;
    if (file->device->driver->dumb_init)
        ret = file->device->driver->dumb_init(bo, width, height, bpp, pitch);
    drm_gem_object_put(bo);
    if (ret) {
        (void)drm_gem_handle_delete(file, handle);
        return ret;
    }
    arg->handle = handle;
    arg->pitch = pitch;
    arg->size = size;
    if (created_handle_out) *created_handle_out = handle;
    (void)map_offset;
    return 0;
}

int drm_bo_ioctl(struct drm_file *file, uint32_t command, void *data,
                 uint32_t *created_handle_out,
                 struct drm_faildiag_context *diagnostics)
{
    if (created_handle_out) *created_handle_out = 0;
    if (!file) return -LINUX_EBADF;
    switch (command) {
    case DRM_IOCTL_MODE_CREATE_DUMB:
        return drm_bo_create_dumb(file, data, diagnostics,
                                  created_handle_out);
    case DRM_IOCTL_MODE_MAP_DUMB: {
        struct drm_mode_map_dumb *arg = data;
        if (!arg) return -LINUX_EFAULT;
        arg->offset = 0;
        int rc=drm_gem_map_offset(file, arg->handle, &arg->offset);
        return file->device->driver->dumb_init && rc==-LINUX_EINVAL ? -LINUX_ENOENT : rc;
    }
    case DRM_IOCTL_MODE_DESTROY_DUMB: {
        struct drm_mode_destroy_dumb *arg = data;
        if (!arg) return -LINUX_EFAULT;
        return drm_gem_handle_delete(file, arg->handle);
    }
    case DRM_IOCTL_GEM_CLOSE: {
        struct drm_gem_close *arg = data;
        if (!arg) return -LINUX_EFAULT;
        return drm_gem_handle_delete(file, arg->handle);
    }
    default:
        return -LINUX_EINVAL;
    }
}
