/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-buf.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/anon_inodes.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/mm.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

static const struct file_operations dma_buf_fops;

/** @brief Export one file and reservation object, independent of descriptor lifetime. */
struct dma_buf *dma_buf_export(const struct dma_buf_export_info *info)
{
    if (!info || !info->priv || !info->ops || !info->ops->map_dma_buf ||
        !info->ops->unmap_dma_buf || !info->ops->release)
        return ERR_PTR(-EINVAL);
    if (!try_module_get(info->owner)) return ERR_PTR(-ENOENT);
    size_t bytes = sizeof(struct dma_buf) + (info->resv ? 0 : sizeof(struct dma_resv));
    struct dma_buf *buf = kzalloc(bytes, GFP_KERNEL_ACCOUNT);
    if (!buf) {
        module_put(info->owner);
        return ERR_PTR(-ENOMEM);
    }
    struct file *file = anon_inode_getfile_fmode("[dmabuf]", &dma_buf_fops, buf,
                                                 info->flags, FMODE_LSEEK);
    if (IS_ERR(file)) {
        module_put(info->owner);
        kfree(buf);
        return ERR_PTR(PTR_ERR(file));
    }
    buf->owner = info->owner;
    buf->file = file;
    buf->priv = info->priv;
    buf->exp_name = info->exp_name;
    buf->ops = info->ops;
    buf->size = info->size;
    i_size_write(file_inode(file), info->size);
    INIT_LIST_HEAD(&buf->attachments);
    mutex_init(&buf->lock);
    init_waitqueue_head(&buf->poll);
    buf->cb_in.poll = buf->cb_out.poll = &buf->poll;
    buf->resv = info->resv;
    if (!buf->resv) {
        buf->resv = (struct dma_resv *)(buf + 1);
        dma_resv_init(buf->resv);
    }
    return buf;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_export, DMA_BUF);

struct dma_buf *dma_buf_get(int fd)
{
    struct file *filp = fget(fd);
    if (!filp) return ERR_PTR(-EBADF);
    if (filp->f_op != &dma_buf_fops) {
        fput(filp);
        return ERR_PTR(-EINVAL);
    }
    return filp->private_data;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_get, DMA_BUF);

void dma_buf_put(struct dma_buf *buf)
{
    fput(buf->file);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_put, DMA_BUF);

/** @brief Attach a retained buffer under the descriptor execution transaction.
 * The importer keeps its DMA-BUF reference through unmap and detach. The
 * attachment independently retains the DMA device, including on removal.
 */
struct dma_buf_attachment *dma_buf_attach(struct dma_buf *buf, struct device *dev)
{
    if (!buf || !buf->ops || !buf->resv || !dev) return ERR_PTR(-EINVAL);
    if (!buf->ops->map_dma_buf || !buf->ops->unmap_dma_buf) return ERR_PTR(-EOPNOTSUPP);
    struct dma_buf_attachment *attach = kzalloc(sizeof(*attach), GFP_KERNEL);
    if (!attach) return ERR_PTR(-ENOMEM);
    attach->dmabuf = buf;
    attach->dev = get_device(dev);
    attach->dir = DMA_NONE;
    int ret = attach->dev ? 0 : -ENODEV;
    if (!ret && buf->ops->attach) ret = buf->ops->attach(buf, attach);
    if (ret) {
        put_device(attach->dev);
        kfree(attach);
        return ERR_PTR(ret);
    }
    list_add_tail(&attach->node, &buf->attachments);
    return attach;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_attach, DMA_BUF);

void dma_buf_detach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
    if (!attach || buf != attach->dmabuf) return;
    if (attach->sgt) buf->ops->unmap_dma_buf(attach, attach->sgt, attach->dir);
    list_del(&attach->node);
    if (buf->ops->detach) buf->ops->detach(buf, attach);
    put_device(attach->dev);
    kfree(attach);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_detach, DMA_BUF);

/** @brief Map in the importer's DMA address space, caching only at exporter request. */
struct sg_table *dma_buf_map_attachment(struct dma_buf_attachment *attach,
                                         enum dma_data_direction dir)
{
    if (!attach || !valid_dma_direction(dir)) return ERR_PTR(-EINVAL);
    if (attach->sgt)
        return attach->dir == DMA_BIDIRECTIONAL || attach->dir == dir ?
               attach->sgt : ERR_PTR(-EBUSY);
    const struct dma_buf_ops *ops = attach->dmabuf->ops;
    struct sg_table *sgt = ops->map_dma_buf(attach, dir);
    if (!sgt) return ERR_PTR(-ENOMEM);
    if (!IS_ERR(sgt) && ops->cache_sgt_mapping) {
        attach->sgt = sgt;
        attach->dir = dir;
    }
    return sgt;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_map_attachment, DMA_BUF);

void dma_buf_unmap_attachment(struct dma_buf_attachment *attach, struct sg_table *sgt,
                              enum dma_data_direction dir)
{
    if (attach->sgt != sgt) attach->dmabuf->ops->unmap_dma_buf(attach, sgt, dir);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_unmap_attachment, DMA_BUF);

/* Reservation modifications are serialized by the same execution transaction
 * as the file table, including these non-reservation-lock caller variants. */
struct sg_table *dma_buf_map_attachment_unlocked(struct dma_buf_attachment *attach,
                                                  enum dma_data_direction dir)
{
    return dma_buf_map_attachment(attach, dir);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_map_attachment_unlocked, DMA_BUF);

void dma_buf_unmap_attachment_unlocked(struct dma_buf_attachment *attach, struct sg_table *sgt,
                                       enum dma_data_direction dir)
{
    dma_buf_unmap_attachment(attach, sgt, dir);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_unmap_attachment_unlocked, DMA_BUF);

int dma_buf_fd(struct dma_buf *buf, int flags)
{
    if (!buf || !buf->file) return -EINVAL;
    int fd = get_unused_fd_flags(flags);
    if (fd >= 0) fd_install(fd, buf->file);
    return fd;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_fd, DMA_BUF);

/** @brief Wait for conflicting device operations before handing memory to the CPU. */
int dma_buf_begin_cpu_access(struct dma_buf *buf, enum dma_data_direction dir)
{
    if (!buf || !valid_dma_direction(dir)) return -EINVAL;
    int ret = buf->ops->begin_cpu_access ? buf->ops->begin_cpu_access(buf, dir) : 0;
    if (ret) return ret;
    long left = dma_resv_wait_timeout(buf->resv, dma_resv_usage_rw(dir != DMA_FROM_DEVICE),
                                      true, MAX_SCHEDULE_TIMEOUT);
    if (left < 0) return left;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return 0;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_begin_cpu_access, DMA_BUF);

int dma_buf_end_cpu_access(struct dma_buf *buf, enum dma_data_direction dir)
{
    if (!buf || !valid_dma_direction(dir)) return -EINVAL;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return buf->ops->end_cpu_access ? buf->ops->end_cpu_access(buf, dir) : 0;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_end_cpu_access, DMA_BUF);

static long dma_buf_set_name(struct dma_buf *buf, const char __user *src)
{
    char *name = kmalloc(DMA_BUF_NAME_LEN, GFP_KERNEL);
    if (!name) return -ENOMEM;
    for (size_t i = 0; i < DMA_BUF_NAME_LEN; ++i) {
        if (copy_from_user(&name[i], src + i, 1)) {
            kfree(name);
            return -EFAULT;
        }
        if (!name[i]) {
            mutex_lock(&buf->lock);
            const char *old = buf->name;
            buf->name = name;
            mutex_unlock(&buf->lock);
            kfree(old);
            return 0;
        }
    }
    kfree(name);
    return -ENAMETOOLONG;
}

/* Reserve the descriptor until its number has reached userspace. */
static int dma_buf_export_sync_file(struct dma_buf *buf, void __user *address)
{
    struct dma_buf_export_sync_file arg;
    if (copy_from_user(&arg, address, sizeof(arg))) return -EFAULT;
    if (!arg.flags || (arg.flags & ~DMA_BUF_SYNC_RW)) return -EINVAL;
    enum dma_resv_usage usage = dma_resv_usage_rw(arg.flags & DMA_BUF_SYNC_WRITE);
    struct dma_fence *fence;
    int ret = dma_resv_get_singleton(buf->resv, usage, &fence);
    if (ret) return ret;
    if (!fence) fence = dma_fence_get_stub();
    struct sync_file *sync = sync_file_create(fence);
    dma_fence_put(fence);
    if (!sync) return -ENOMEM;
    arg.fd = get_unused_fd_flags(O_CLOEXEC);
    if (arg.fd < 0) {
        fput(sync->file);
        return arg.fd;
    }
    if (copy_to_user(address, &arg, sizeof(arg))) {
        put_unused_fd(arg.fd);
        fput(sync->file);
        return -EFAULT;
    }
    fd_install(arg.fd, sync->file);
    return 0;
}

static int dma_buf_import_sync_file(struct dma_buf *buf, void __user *address)
{
    struct dma_buf_import_sync_file arg;
    if (copy_from_user(&arg, address, sizeof(arg))) return -EFAULT;
    if (!arg.flags || (arg.flags & ~DMA_BUF_SYNC_RW)) return -EINVAL;
    enum dma_resv_usage usage = arg.flags & DMA_BUF_SYNC_WRITE ?
                                DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ;
    struct dma_fence *fence = sync_file_get_fence(arg.fd);
    if (!fence) return -EINVAL;
    struct dma_resv *resv = buf->resv;
    int rc = dma_resv_lock_interruptible(resv, NULL);
    if (!rc) {
        struct dma_fence_unwrap cursor;
        struct dma_fence *f;
        unsigned int count = 0;
        dma_fence_unwrap_for_each(f, &cursor, fence) ++count;
        rc = dma_resv_reserve_fences(resv, count);
        if (!rc)
            dma_fence_unwrap_for_each(f, &cursor, fence) dma_resv_add_fence(resv, f, usage);
        dma_resv_unlock(resv);
    }
    dma_fence_put(fence);
    return rc;
}

/** @brief Synchronize CPU access or exchange a DMA-BUF fence snapshot. */
static long dma_buf_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
    struct dma_buf *buf = file->private_data;
    void __user *address = (void __user *)argument;
    if (command == DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
        return dma_buf_export_sync_file(buf, address);
    if (command == DMA_BUF_IOCTL_IMPORT_SYNC_FILE)
        return dma_buf_import_sync_file(buf, address);
    if (command == DMA_BUF_SET_NAME_A || command == DMA_BUF_SET_NAME_B)
        return dma_buf_set_name(buf, address);
    if (command != DMA_BUF_IOCTL_SYNC) return -ENOTTY;
    struct dma_buf_sync sync;
    if (copy_from_user(&sync, address, sizeof(sync))) return -EFAULT;
    if ((sync.flags & ~(uint64_t)DMA_BUF_SYNC_VALID_FLAGS_MASK) || !(sync.flags & DMA_BUF_SYNC_RW))
        return -EINVAL;
    enum dma_data_direction dir = DMA_BIDIRECTIONAL;
    if ((sync.flags & DMA_BUF_SYNC_RW) == DMA_BUF_SYNC_READ) dir = DMA_FROM_DEVICE;
    if ((sync.flags & DMA_BUF_SYNC_RW) == DMA_BUF_SYNC_WRITE) dir = DMA_TO_DEVICE;
    if (sync.flags & DMA_BUF_SYNC_END) return dma_buf_end_cpu_access(buf, dir);
    return dma_buf_begin_cpu_access(buf, dir);
}

static void wake_poll(struct dma_fence *fence, struct dma_fence_cb *cb)
{
    (void)fence;
    struct dma_buf_poll_cb_t *poll = container_of(cb, struct dma_buf_poll_cb_t, cb);
    __atomic_store_n(&poll->active, 0, __ATOMIC_RELEASE);
    wake_up_all(poll->poll);
}

static void remove_poll(struct dma_buf_poll_cb_t *poll)
{
    if (!poll->fence) return;
    dma_fence_remove_callback(poll->fence, &poll->cb);
    dma_fence_put(poll->fence);
    poll->fence = NULL;
    poll->active = 0;
}

static __poll_t poll_resv(struct dma_buf *buf, struct dma_buf_poll_cb_t *poll,
                          enum dma_resv_usage usage, __poll_t events, bool arm)
{
    if (!events) return 0;
    if (dma_resv_test_signaled(buf->resv, usage)) return events;
    if (!arm) return 0;
    mutex_lock(&buf->lock);
    if (__atomic_load_n(&poll->active, __ATOMIC_ACQUIRE)) {
        mutex_unlock(&buf->lock);
        return 0;
    }
    remove_poll(poll);
    int ret = dma_resv_get_singleton(buf->resv, usage, &poll->fence);
    if (!ret && poll->fence) {
        poll->active = events;
        INIT_LIST_HEAD(&poll->cb.node);
        if (!dma_fence_add_callback(poll->fence, &poll->cb, wake_poll))
            events = 0;
        else
            remove_poll(poll);
    }
    mutex_unlock(&buf->lock);
    return ret ? POLLERR : events;
}

static __poll_t dma_buf_poll(struct file *file, poll_table *wait)
{
    struct dma_buf *buf = file->private_data;
    poll_wait(file, &buf->poll, wait);
    __poll_t events = poll_requested_events(wait);
    bool arm = !poll_does_not_wait(wait);
    return poll_resv(buf, &buf->cb_in, DMA_RESV_USAGE_WRITE, events & (POLLIN | POLLRDNORM), arm) |
           poll_resv(buf, &buf->cb_out, DMA_RESV_USAGE_READ, events & (POLLOUT | POLLWRNORM), arm);
}

static int dma_buf_file_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct dma_buf *buf = file->private_data;
    remove_poll(&buf->cb_in);
    remove_poll(&buf->cb_out);
    buf->ops->release(buf);
    if (buf->resv == (struct dma_resv *)(buf + 1)) dma_resv_fini(buf->resv);
    module_put(buf->owner);
    kfree(buf->name);
    kfree(buf);
    return 0;
}

static loff_t dma_buf_llseek(struct file *file, loff_t offset, int whence)
{
    const struct dma_buf *buf = file->private_data;
    if (offset || (whence != SEEK_SET && whence != SEEK_END)) return -EINVAL;
    return whence == SEEK_END ? buf->size : 0;
}

/** @brief Redirect a VMA to the exporter after checking its page range. */
int dma_buf_mmap(struct dma_buf *buf, struct vm_area_struct *vma, unsigned long pgoff)
{
    if (!buf || !vma || !buf->ops->mmap) return -EINVAL;
    unsigned long end = pgoff + vma_pages(vma);
    if (end < pgoff) return -EOVERFLOW;
    if (end > buf->size >> PAGE_SHIFT) return -EINVAL;
    vma_set_file(vma, buf->file);
    vma->vm_pgoff = pgoff;
    return buf->ops->mmap(buf, vma);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_mmap, DMA_BUF);

static int dma_buf_file_mmap(struct file *file, struct vm_area_struct *vma)
{
    return dma_buf_mmap(file->private_data, vma, vma->vm_pgoff);
}

static const struct file_operations dma_buf_fops = {
    .release = dma_buf_file_release,
    .poll = dma_buf_poll,
    .llseek = dma_buf_llseek,
    .unlocked_ioctl = dma_buf_ioctl,
    .compat_ioctl = dma_buf_ioctl,
    .mmap = dma_buf_file_mmap,
};

/** @brief Reuse the exporter mapping while the reservation lock is held. */
int dma_buf_vmap(struct dma_buf *buf, struct iosys_map *map)
{
    if (!buf || !map || !buf->ops->vmap) return -EINVAL;
    iosys_map_clear(map);
    if (!buf->vmapping_counter) {
        int ret = buf->ops->vmap(buf, &buf->vmap_ptr);
        if (ret) return ret;
    }
    ++buf->vmapping_counter;
    *map = buf->vmap_ptr;
    return 0;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_vmap, DMA_BUF);

void dma_buf_vunmap(struct dma_buf *buf, struct iosys_map *map)
{
    if (!buf || !buf->vmapping_counter || !map) return;
    if (!--buf->vmapping_counter) {
        if (buf->ops->vunmap) buf->ops->vunmap(buf, &buf->vmap_ptr);
        iosys_map_clear(&buf->vmap_ptr);
    }
    iosys_map_clear(map);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_vunmap, DMA_BUF);

int dma_buf_vmap_unlocked(struct dma_buf *buf, struct iosys_map *map)
{
    int ret = dma_resv_lock(buf->resv, NULL);
    if (ret) return ret;
    ret = dma_buf_vmap(buf, map);
    dma_resv_unlock(buf->resv);
    return ret;
}
EXPORT_SYMBOL_NS_GPL(dma_buf_vmap_unlocked, DMA_BUF);

void dma_buf_vunmap_unlocked(struct dma_buf *buf, struct iosys_map *map)
{
    if (dma_resv_lock(buf->resv, NULL)) return;
    dma_buf_vunmap(buf, map);
    dma_resv_unlock(buf->resv);
}
EXPORT_SYMBOL_NS_GPL(dma_buf_vunmap_unlocked, DMA_BUF);
