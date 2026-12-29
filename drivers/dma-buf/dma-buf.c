/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-buf.h>
#include <linux/device.h>
#include <linux/export.h>
#include <reliefnt/file.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>

/* The canonical open file, including its provider pin, is the dma_buf's
 * only reference counter. No parallel lifetime is tied to descriptor slots. */
struct dma_buf *dma_buf_get(int fd)
{
    struct file *filp = fget(fd);
    if (!filp) return ERR_PTR(-EBADF);
    struct task_file *file = task_file_from_filp(filp);
    if (file->kind != TASK_FILE_KIND_DRM_PRIME || !file->drm_prime_file || !filp->private_data) {
        fput(filp);
        return ERR_PTR(-EINVAL);
    }
    return filp->private_data;
}
EXPORT_SYMBOL(dma_buf_get);

void dma_buf_put(struct dma_buf *buf)
{
    fput(buf->file);
}
EXPORT_SYMBOL(dma_buf_put);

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
    ++buf->resv->attachments;
    return attach;
}
EXPORT_SYMBOL(dma_buf_attach);

void dma_buf_detach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
    if (!attach || buf != attach->dmabuf) return;
    if (attach->sgt) buf->ops->unmap_dma_buf(attach, attach->sgt, attach->dir);
    list_del(&attach->node);
    --buf->resv->attachments;
    if (buf->ops->detach) buf->ops->detach(buf, attach);
    put_device(attach->dev);
    kfree(attach);
}
EXPORT_SYMBOL(dma_buf_detach);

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
EXPORT_SYMBOL(dma_buf_map_attachment);

void dma_buf_unmap_attachment(struct dma_buf_attachment *attach, struct sg_table *sgt,
                              enum dma_data_direction dir)
{
    if (attach->sgt != sgt) attach->dmabuf->ops->unmap_dma_buf(attach, sgt, dir);
}
EXPORT_SYMBOL(dma_buf_unmap_attachment);

/* Reservation modifications are serialized by the same execution transaction
 * as the file table, including these non-reservation-lock caller variants. */
struct sg_table *dma_buf_map_attachment_unlocked(struct dma_buf_attachment *attach,
                                                  enum dma_data_direction dir)
{
    return dma_buf_map_attachment(attach, dir);
}
EXPORT_SYMBOL(dma_buf_map_attachment_unlocked);

void dma_buf_unmap_attachment_unlocked(struct dma_buf_attachment *attach, struct sg_table *sgt,
                                       enum dma_data_direction dir)
{
    dma_buf_unmap_attachment(attach, sgt, dir);
}
EXPORT_SYMBOL(dma_buf_unmap_attachment_unlocked);

int dma_buf_fd(struct dma_buf *buf, int flags)
{
    if (!buf || !buf->file) return -EINVAL;
    struct task *task = sched_current_task();
    int fd = task_install_fd_reference(task, 0, task_file_from_filp(buf->file),
                                       (flags & LINUX_O_CLOEXEC) ? RELIEFOS_FD_CLOEXEC : 0);
    if (fd < 0) return fd;
    dma_buf_put(buf);
    return fd;
}
EXPORT_SYMBOL(dma_buf_fd);

/* An unfinished access returns -EAGAIN to the syscall continuation. The
 * execution owner must be dropped before the driver can retire more jobs. */
int dma_buf_begin_cpu_access(struct dma_buf *buf, enum dma_data_direction dir)
{
    if (!buf || !valid_dma_direction(dir)) return -EINVAL;
    int ret = buf->ops->begin_cpu_access ? buf->ops->begin_cpu_access(buf, dir) : 0;
    if (ret) return ret;
    if (!dma_resv_test_signaled(buf->resv, dma_resv_usage_rw(dir != DMA_FROM_DEVICE)))
        return -EAGAIN;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return 0;
}
EXPORT_SYMBOL(dma_buf_begin_cpu_access);

int dma_buf_end_cpu_access(struct dma_buf *buf, enum dma_data_direction dir)
{
    if (!buf || !valid_dma_direction(dir)) return -EINVAL;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return buf->ops->end_cpu_access ? buf->ops->end_cpu_access(buf, dir) : 0;
}
EXPORT_SYMBOL(dma_buf_end_cpu_access);
