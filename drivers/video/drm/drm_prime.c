#include "drm_internal.h"
#include "file_ops.h"
#include "sync.h"
#include <linux/ioctl.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/export.h>
#include <drm/drm_prime.h>
#ifdef CONFIG_DRM_VIRTIO_GPU
#include "virtio/internal.h"
#endif
#include <reliefnt/futex.h>

#include <drm/drm.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/mman.h>
#include <reliefnt/heap.h>
#include <reliefnt/file.h>
#include <reliefnt/sched.h>
#include <reliefnt/time.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/usercopy.h>


#define DRM_PRIME_FD_RDWR LINUX_O_RDWR
#define DRM_PRIME_FD_CLOEXEC LINUX_O_CLOEXEC

struct drm_prime_file {
    struct dma_buf base;
    struct drm_device *device;
    struct drm_gem_object *bo;
    void *object;
    void (*put)(void *);
    struct task_file **object_cache;
    bool cache_bound;
};

static int prime_begin_cpu_access(struct dma_buf *buf, enum dma_data_direction dir)
{
    (void)dir;
    struct drm_prime_file *prime = container_of(buf, struct drm_prime_file, base);
    if (prime->device->driver->retire) prime->device->driver->retire(prime->device, 128);
#ifdef CONFIG_DRM_VIRTIO_GPU
    struct vg_resource *resource = prime->bo ? drm_bo_virtio(prime->bo) : NULL;
    if (resource && resource->gpu->fault) return -EIO;
    if (resource && resource->error) return resource->error;
#endif
    return prime->bo && drm_bo_gpu_busy(prime->bo) ? -EAGAIN : 0;
}

static void prime_release(struct dma_buf *buf)
{
    struct drm_prime_file *prime = container_of(buf, struct drm_prime_file, base);
    if (prime->bo) {
        if (prime->bo->dma_buf == buf) prime->bo->dma_buf = NULL;
        if (prime->cache_bound) drm_bo_prime_unbind(prime->bo, task_file_from_filp(buf->file));
        drm_gem_object_put(prime->bo);
    }
    if (prime->object_cache) *prime->object_cache = NULL;
    if (prime->put) prime->put(prime->object);
    drm_dev_put(prime->device);
    kernel_free(prime);
}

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
static struct sg_table *prime_map_dma_buf(struct dma_buf_attachment *attach,
                                          enum dma_data_direction dir)
{
    struct drm_prime_file *prime = container_of(attach->dmabuf, struct drm_prime_file, base);
    struct drm_gem_object *obj = prime->bo;
    if (!obj || !obj->funcs->get_sg_table) return ERR_PTR(-EOPNOTSUPP);
    struct sg_table *sgt = obj->funcs->get_sg_table(obj);
    if (IS_ERR_OR_NULL(sgt)) return sgt ? sgt : ERR_PTR(-ENOMEM);
    int ret = dma_map_sgtable(attach->dev, sgt, dir, 0);
    if (!ret) return sgt;
    sg_free_table(sgt);
    kfree(sgt);
    return ERR_PTR(ret);
}

static void prime_unmap_dma_buf(struct dma_buf_attachment *attach, struct sg_table *sgt,
                                enum dma_data_direction dir)
{
    dma_unmap_sgtable(attach->dev, sgt, dir, 0);
    sg_free_table(sgt);
    kfree(sgt);
}

static const struct dma_buf_ops prime_ops = {
    .map_dma_buf = prime_map_dma_buf, .unmap_dma_buf = prime_unmap_dma_buf,
    .begin_cpu_access = prime_begin_cpu_access, .release = prime_release,
};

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
    struct drm_prime_file *source = buf->ops == &prime_ops ?
        container_of(buf, struct drm_prime_file, base) : NULL;
    if (source && !source->bo) return ERR_PTR(-EOPNOTSUPP);
    if (source && source->device == dev) {
        drm_gem_object_get(source->bo);
        return source->bo;
    }
    if (!source && !dev->driver->gem_prime_import_sg_table) return ERR_PTR(-EOPNOTSUPP);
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
    if (dev->driver->gem_prime_import_sg_table)
        obj = dev->driver->gem_prime_import_sg_table(dev, attach, sgt);
    else
        obj = drm_bo_import(dev, source->bo, sgt);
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

void drm_prime_file_open(struct task_file *file, struct file *filp)
{
    struct dma_buf *buf = &file->drm_prime_file->base;
    buf->file = filp;
    filp->private_data = buf;
}

static uint64_t drm_prime_next_ino;

/**
 * @brief Allocate a new descriptor slot referring to an existing cached PRIME
 *        open-file description.
 * @param task Caller receiving the descriptor.
 * @param description Existing shared PRIME OFD retaining the buffer object.
 * @param flags DRM export flags; only descriptor-local CLOEXEC is applied here.
 * @param fd_out Required output receiving the new descriptor number.
 * @return Zero after the slot retains description, or a negative errno; no
 *         descriptor is published on failure.
 */
static int drm_prime_dup_cached(struct task *task,
                                struct task_file *description,
                                uint32_t flags, int *fd_out)
{
    int fd = task_install_fd_reference(task, 0, description,
                                       (flags & DRM_PRIME_FD_CLOEXEC) ? RELIEFOS_FD_CLOEXEC : 0);
    if (fd < 0) return fd;
    *fd_out = fd;
    return 0;
}

/* Owns prime and its backing reference on entry, including error paths. */
static int drm_prime_new_fd(struct task *task, struct drm_prime_file *prime,
                            uint32_t flags, uint64_t size)
{
    struct task_file *slot;
    int fd = task_allocate_fd(task, 0, &slot);
    if (fd < 0) {
        drm_gem_object_put(prime->bo);
        if (prime->put)
            prime->put(prime->object);
        kernel_free(prime);
        return fd;
    }
    uint64_t ino = __atomic_add_fetch(&drm_prime_next_ino, 1, __ATOMIC_RELAXED);
    if (!ino)
        ino = __atomic_add_fetch(&drm_prime_next_ino, 1, __ATOMIC_RELAXED);
    slot->kind = TASK_FILE_KIND_DRM_PRIME;
    slot->flags = (flags & DRM_PRIME_FD_RDWR) ? RELIEFOS_O_RDWR : RELIEFOS_O_RDONLY;
    slot->node.type = RELIEFOS_FS_TYPE_FILE;
    slot->node.size = size;
    drm_dev_get(prime->device);
    INIT_LIST_HEAD(&prime->base.attachments);
    prime->base.size = size;
    prime->base.exp_name = prime->device->driver->name;
    prime->base.ops = &prime_ops;
    prime->base.priv = prime->bo ? (void *)prime->bo : prime->object;
    if (prime->bo) prime->base.resv = prime->bo->resv;
    slot->drm_prime_file = prime;
    slot->drm_prime_size = size;
    slot->drm_prime_ino = ino;
    slot->drm_prime_uid = task->fsuid;
    slot->drm_prime_gid = task->fsgid;
    slot->fd_flags = (flags & DRM_PRIME_FD_CLOEXEC) ? RELIEFOS_FD_CLOEXEC : 0;
    int ret = drm_character_attach_anonymous(task, slot);
    if (ret) {
        drm_prime_file_close(task_file_description(slot));
        task_discard_file_fd(task, fd);
        return ret;
    }
    return fd;
}

int drm_prime_export_object(struct task *task, struct drm_device *device, uint32_t flags,
                            uint64_t size, void *object, void (*put)(void *), struct task_file **cache,
                            struct dma_resv *resv)
{
    if (cache && *cache) {
        int fd;
        int ret = drm_prime_dup_cached(task, *cache, flags, &fd);
        put(object);
        return ret ? ret : fd;
    }
    struct drm_prime_file *prime = kernel_malloc(sizeof(*prime));
    if (!prime) {
        put(object);
        return -ENOMEM;
    }
    *prime = (struct drm_prime_file){.device = device, .object = object, .put = put, .base.resv = resv};
    int fd = drm_prime_new_fd(task, prime, flags, size);
    if (fd < 0 || !cache)
        return fd;
    struct task_file *description = task_file_get(task_file_for_fd(task, fd));
    if (!description) {
        task_discard_file_fd(task, fd);
        return -ENOMEM;
    }
    *cache = description;
    prime->object_cache = cache;
    task_file_put(description);
    return fd;
}

void *drm_prime_lookup_object(struct task_file *source, const struct drm_device *device)
{
    struct drm_prime_file *prime = source ? source->drm_prime_file : NULL;
    return prime && prime->device == device ? prime->object : NULL;
}

/** @brief Borrow the BO of a matching PRIME OFD under execution ownership. */
struct drm_gem_object *drm_prime_lookup_bo(struct task_file *source, const struct drm_device *device)
{
    struct drm_prime_file *prime = source ? source->drm_prime_file : NULL;
    return prime && prime->device == device ? prime->bo : NULL;
}

/** @brief Export a file-authorized VirtGPU GEM object using a canonical DMA-BUF.
 * @param task Execution-owned caller. @param file GEM namespace. @param argument
 * Copied Linux export. @param created_fd_out Rollback output.
 * @return Zero or errno; provider/BO pins precede publication and unwind together.
 */
static int drm_prime_export_bo(struct task *task,struct drm_file *file,
                              struct drm_prime_handle *argument,int *created_fd_out)
{
    struct drm_gem_object *bo=drm_gem_object_lookup(file,argument->handle);
    if (bo && bo->import_attach) {
        struct file *origin = bo->import_attach->dmabuf->file;
        int rc = drm_prime_dup_cached(task, task_file_from_filp(origin), argument->flags,
                                       &argument->fd);
        drm_gem_object_put(bo);
        if (!rc && created_fd_out) *created_fd_out = argument->fd;
        return rc;
    }
    if (!bo || (!file->device->driver->prime_bo && !drm_bo_virtio(bo))) {
        drm_gem_object_put(bo);
        return -ENOENT;
    }
    struct task_file *cached=drm_bo_prime_description(bo);
    int fd=-1,rc;
    if(cached) {
        rc=drm_prime_dup_cached(task,cached,argument->flags,&fd);
        drm_gem_object_put(bo);if(rc)return rc;
    } else {
        struct drm_prime_file *prime=kernel_malloc(sizeof(*prime));
        if(!prime){drm_gem_object_put(bo);return -LINUX_ENOMEM;}
        *prime=(struct drm_prime_file){.bo=bo,.device=file->device};
        fd = drm_prime_new_fd(task, prime, argument->flags, drm_bo_size(bo));
        if (fd < 0)
            return fd;
        struct task_file *description=task_file_get(task_file_for_fd(task, fd));
        if(!description){task_discard_file_fd(task,fd);return -LINUX_ENOMEM;}
        rc=drm_bo_prime_bind(bo,description);
        if (!rc) {
            prime->cache_bound = true;
            bo->dma_buf = &prime->base;
        }
        task_file_put(description);
        if(rc){task_discard_file_fd(task,fd);return rc;}
    }
    argument->fd=fd;if(created_fd_out)*created_fd_out=fd;return 0;
}

const struct drm_driver *drm_prime_mmap_driver(const struct task_file *file)
{
    const struct drm_prime_file *prime = file->drm_prime_file;
    return prime && prime->device ? prime->device->driver : NULL;
}

/** @brief Resolve retained GEM pages for an admitted DMA-BUF mapping.
 * @param file Provider-pinned PRIME OFD. @param offset Byte offset. @param length
 * Page-rounded range. @param out Owned BO output. @return Zero or errno.
 */
int drm_prime_mmap_bo(struct task_file *file,uint64_t offset,uint64_t length,struct drm_gem_object **out)
{
    if(!out)return -LINUX_EINVAL;*out=NULL;
    struct drm_prime_file *prime=file ? file->drm_prime_file : NULL;
    if(!prime || !prime->bo || (offset&4095) || !length || offset>drm_bo_size(prime->bo) ||
       length>drm_bo_size(prime->bo)-offset)return -LINUX_EINVAL;
    drm_gem_object_get(prime->bo);*out=prime->bo;return 0;
}

/**
 * @brief Handle the two supported core PRIME ioctls on an authorized DRM OFD.
 * @param task Caller for fd allocation and user-independent input processing.
 * @param file Primary or render DRM OFD whose per-file handle table is used.
 * @param command PRIME_HANDLE_TO_FD or PRIME_FD_TO_HANDLE.
 * @param data Copied kernel ioctl structure with fields in/out as specified.
 * @param created_fd_out Optional syscall rollback output for exported fd.
 * @param created_handle_out Optional output for newly granted GEM handles.
 * @return Zero on supported success, negative errno for invalid/unsupported
 *         requests; descriptor and handle outputs remain failure-atomic.
 */
int drm_prime_ioctl(struct task *task, struct drm_file *file,
                    uint32_t command, void *data, int *created_fd_out,
                    uint32_t *created_handle_out, uint32_t *created_object_out)
{
    if (created_fd_out) *created_fd_out = -1;
    if (!task || !file || !data) return -LINUX_EINVAL;
    struct drm_prime_handle *argument = data;
    const struct drm_driver *driver = file->device->driver;
    if (command == DRM_IOCTL_PRIME_HANDLE_TO_FD) {
        if (argument->flags & ~(DRM_PRIME_FD_CLOEXEC | DRM_PRIME_FD_RDWR))
            return -EINVAL;
        if (driver->prime_export) {
            int ret = driver->prime_export(task, file, argument);
            if (ret != -ENOENT) {
                if (!ret && created_fd_out)
                    *created_fd_out = argument->fd;
                return ret;
            }
        }
        return drm_prime_export_bo(task, file, argument, created_fd_out);
    }
    if (command != DRM_IOCTL_PRIME_FD_TO_HANDLE) return -LINUX_EOPNOTSUPP;
    if (argument->flags) return -LINUX_EINVAL;
    struct task_file *source = task_file_for_fd(task, argument->fd);
    if (!source) return -LINUX_EBADF;
    struct drm_prime_file *prime = source->drm_prime_file;
    if (!prime) return -EINVAL;
    if (prime->object && prime->device == file->device && driver->prime_import) {
        int ret = driver->prime_import(file, prime->object, &argument->handle);
        if (!ret && created_object_out)
            *created_object_out = argument->handle;
        return ret;
    }
    if (!prime->bo)
        return -EINVAL;
    if (drm_gem_find_dma_buf(file, &prime->base, &argument->handle)) return 0;
    struct drm_gem_object *bo = drm_gem_prime_import(file->device, &prime->base);
    if (IS_ERR(bo)) return PTR_ERR(bo);
    bool created = false;
    int rc = drm_gem_handle_import(file, bo, &argument->handle, &created);
    drm_gem_object_put(bo);
    if (!rc && created && created_handle_out) *created_handle_out = argument->handle;
    return rc;
}

/**
 * @brief Drop cached-export association and the PRIME OFD's retained BO
 *        when its final shared descriptor reference closes.
 * @param file Final PRIME open-file description being destroyed; null or a
 *             non-PRIME description is ignored.
 * @note This releases resource ownership only; it does not release the
 *       exporter card OFD or its master identity.
 */
void drm_prime_file_close(struct task_file *file)
{
    if (!file || !file->drm_prime_file) return;
    struct drm_prime_file *prime = file->drm_prime_file;
    file->drm_prime_file = NULL;
    prime->base.ops->release(&prime->base);
}

/**
 * @brief Report immediate ready bits for the opaque DMA-BUF's empty reservation.
 * @param file PRIME buffer description queried by poll.
 * @param events Requested poll events; unsupported bits are ignored.
 * @return Requested subset of POLLIN/POLLRDNORM/POLLOUT/POLLWRNORM, or zero
 *         when file is not a PRIME description.
 */
uint32_t drm_prime_file_poll(const struct task_file *file, uint32_t events)
{
    if (!file || !file->drm_prime_file) return 0;
    struct drm_prime_file *prime = file->drm_prime_file;
    if (prime->bo && drm_bo_gpu_busy(prime->bo)) return 0;
    struct dma_resv *resv = prime->base.resv;
    uint32_t ready = 0;
    if (dma_resv_test_signaled(resv, DMA_RESV_USAGE_WRITE)) ready |= POLLIN | POLLRDNORM;
    if (dma_resv_test_signaled(resv, DMA_RESV_USAGE_READ)) ready |= POLLOUT | POLLWRNORM;
    return events & ready;
}

/**
 * @brief Implement the opaque TTM object's zero-offset SET and END seeks.
 * @param file PRIME buffer description holding the exported page-aligned size.
 * @param offset Requested offset; nonzero offsets are unsupported.
 * @param whence ReliefNT SEEK_SET or SEEK_END selector.
 * @return Zero for SEEK_SET, size for SEEK_END, or a negative errno.
 */
int64_t drm_prime_file_llseek(struct task_file *file, int64_t offset,
                              uint32_t whence)
{
    if (!file || !file->drm_prime_file) return -LINUX_EBADF;
    if (offset != 0) return -LINUX_EINVAL;
    if (whence == RELIEFOS_SEEK_SET) return 0;
    if (whence == RELIEFOS_SEEK_END) return (int64_t)file->drm_prime_size;
    return -LINUX_EINVAL;
}

/**
 * @brief Apply OFD mode checks before reporting unsupported opaque-object I/O.
 * @param file PRIME buffer description to access.
 * @param writing True for write, false for read.
 * @return Negative EBADF when OFD access mode denies the operation; otherwise
 *         negative EINVAL because the opaque surface has no byte stream.
 */
int64_t drm_prime_file_rw(const struct task_file *file, bool writing)
{
    if (!file || !file->drm_prime_file) return -LINUX_EBADF;
    if (writing && !file_can_write(file)) return -LINUX_EBADF;
    if (!writing && !file_can_read(file)) return -LINUX_EBADF;
    return -LINUX_EINVAL;
}

/* Copy and fault in the output before allocating an fd. On a late copy
 * fault the OFD drops exactly the snapshot acquired by this call. */
static int prime_export_sync_file(struct task *task, struct drm_prime_file *prime,
                                  uint64_t address)
{
    struct dma_buf_export_sync_file arg;
#ifdef CONFIG_SWAP
    int prep = drm_user_import(task, &arg, address, sizeof(arg));
    if (prep) return prep;
#else
    if (user_copy_from_task(task, &arg, address, sizeof(arg)) < 0) return -EFAULT;
#endif
    if (!arg.flags || (arg.flags & ~DMA_BUF_SYNC_RW)) return -EINVAL;
#ifdef CONFIG_SWAP
    prep = drm_user_prepare(task, address, sizeof(arg), true);
    if (prep) return prep;
#endif
    enum dma_resv_usage usage = dma_resv_usage_rw(arg.flags & DMA_BUF_SYNC_WRITE);
    int ret = drm_sync_export_resv(task, prime->base.resv, usage, &arg.fd);
    if (ret) return ret;
    if (user_copy_to_task(task, address, &arg, sizeof(arg)) < 0) {
        task_discard_file_fd(task, arg.fd);
        return -EFAULT;
    }
    return 0;
}

/** @brief Import the producer's access direction, distinct from a waiter's dependencies. */
static int prime_import_sync_file(struct task *task, struct drm_prime_file *prime,
                                  uint64_t address)
{
    struct dma_buf_import_sync_file arg;
#ifdef CONFIG_SWAP
    int ret = drm_user_import(task, &arg, address, sizeof(arg));
    if (ret) return ret;
#else
    if (user_copy_from_task(task, &arg, address, sizeof(arg)) < 0) return -EFAULT;
#endif
    if (!arg.flags || (arg.flags & ~DMA_BUF_SYNC_RW)) return -EINVAL;
    enum dma_resv_usage usage = arg.flags & DMA_BUF_SYNC_WRITE ?
                                DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ;
    return drm_sync_import_resv(task, prime->base.resv, usage, arg.fd);
}

/** @brief Synchronize CPU access or exchange a DMA-BUF fence snapshot. */
int64_t drm_prime_file_ioctl(struct task *task, struct task_file *file,
                             uint32_t command, uint64_t argument)
{
    if (!task || !file || !file->drm_prime_file) return -EBADF;
    struct drm_prime_file *prime = file->drm_prime_file;
    if (command == DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
        return prime_export_sync_file(task, prime, argument);
    if (command == DMA_BUF_IOCTL_IMPORT_SYNC_FILE)
        return prime_import_sync_file(task, prime, argument);
    if (command != DMA_BUF_IOCTL_SYNC) return -ENOTTY;
    struct dma_buf_sync sync;
#ifdef CONFIG_SWAP
    int prep = drm_user_import(task, &sync, argument, sizeof(sync));
    if (prep) return prep;
#else
    if (user_copy_from_task(task, &sync, argument, sizeof(sync)) < 0) return -EFAULT;
#endif
    if ((sync.flags & ~(uint64_t)DMA_BUF_SYNC_VALID_FLAGS_MASK) || !(sync.flags & DMA_BUF_SYNC_RW))
        return -EINVAL;
    enum dma_data_direction dir = DMA_BIDIRECTIONAL;
    if ((sync.flags & DMA_BUF_SYNC_RW) == DMA_BUF_SYNC_READ) dir = DMA_FROM_DEVICE;
    if ((sync.flags & DMA_BUF_SYNC_RW) == DMA_BUF_SYNC_WRITE) dir = DMA_TO_DEVICE;
    if (sync.flags & DMA_BUF_SYNC_END) return dma_buf_end_cpu_access(&prime->base, dir);
    int ret = dma_buf_begin_cpu_access(&prime->base, dir);
    if (ret != -EAGAIN) return ret;
    sched_sleep_current_until(time_ticks() + 1);
    return KERNEL_SYSCALL_BLOCKED;
}

/**
 * @brief Enforce canonical OFD access precedence for a PRIME buffer mapping.
 * @param file PRIME description being mapped.
 * @param flags Linux mmap flags, including MAP_SHARED when applicable.
 * @param protection Requested PROT_* access bits.
 * @return Negative EACCES when read/write access is forbidden by the OFD mode;
 *         otherwise zero for a GEM-backed export or negative EINVAL.
 */
int drm_prime_file_mmap(struct task_file *file, uint64_t flags,
                        uint64_t protection)
{
    if (!file || !file->drm_prime_file) return -LINUX_EBADF;
    if (!file_can_read(file)) return -LINUX_EACCES;
    if ((flags & LINUX_MAP_SHARED) && (protection & LINUX_PROT_WRITE) &&
        !file_can_write(file))
        return -LINUX_EACCES;
    return file->drm_prime_file->bo ? 0 : -LINUX_EINVAL;
}
