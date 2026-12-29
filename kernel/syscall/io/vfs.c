/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/fs.h>
#include <linux/uio.h>
#include <linux/export.h>

/** @brief Submit synchronous iterator I/O without changing the descriptor offset
 * unless the caller supplies its address. Kernel vectors never cross usercopy.
 */
static ssize_t iter_io(struct file *file, struct iov_iter *iter, loff_t *pos,
                       rwf_t flags, bool writing)
{
    if (!(file->f_mode & (writing ? FMODE_WRITE : FMODE_READ))) return -EBADF;
    if (!(file->f_mode & (writing ? FMODE_CAN_WRITE : FMODE_CAN_READ)) ||
        !file->f_op || iov_iter_rw(iter) != writing) return -EINVAL;
    ssize_t (*op)(struct kiocb *, struct iov_iter *) =
        writing ? file->f_op->write_iter : file->f_op->read_iter;
    if (!op) return -EINVAL;
    struct kiocb iocb;
    init_sync_kiocb(&iocb, file);
    if (writing) iocb.ki_flags |= IOCB_WRITE;
    int rc = kiocb_set_rw_flags(&iocb, flags, writing);
    if (rc) return rc;
    iocb.ki_pos = pos ? *pos : 0;
    if (iocb.ki_pos < 0) return -EINVAL;
    if (!iov_iter_count(iter)) return 0;
    iov_iter_truncate(iter, MAX_RW_COUNT);
    ssize_t done = op(&iocb, iter);
    if (done > 0 && pos) *pos = iocb.ki_pos;
    return done;
}

ssize_t vfs_iter_read(struct file *file, struct iov_iter *iter, loff_t *pos, rwf_t flags)
{
    return iter_io(file, iter, pos, flags, false);
}
EXPORT_SYMBOL(vfs_iter_read);

ssize_t vfs_iter_write(struct file *file, struct iov_iter *iter, loff_t *pos, rwf_t flags)
{
    return iter_io(file, iter, pos, flags, true);
}
EXPORT_SYMBOL(vfs_iter_write);

ssize_t vfs_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    if (!(file->f_mode & FMODE_READ)) return -EBADF;
    if (!(file->f_mode & FMODE_CAN_READ) || !file->f_op) return -EINVAL;
    if (count > MAX_RW_COUNT) count = MAX_RW_COUNT;
    if (file->f_op->read) return file->f_op->read(file, buf, count, pos);
    struct iov_iter iter;
    iov_iter_ubuf(&iter, ITER_DEST, buf, count);
    return vfs_iter_read(file, &iter, pos, 0);
}
EXPORT_SYMBOL(vfs_read);

ssize_t vfs_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
    if (!(file->f_mode & FMODE_WRITE)) return -EBADF;
    if (!(file->f_mode & FMODE_CAN_WRITE) || !file->f_op) return -EINVAL;
    if (count > MAX_RW_COUNT) count = MAX_RW_COUNT;
    if (file->f_op->write) return file->f_op->write(file, buf, count, pos);
    struct iov_iter iter;
    iov_iter_ubuf(&iter, ITER_SOURCE, (void *)buf, count);
    return vfs_iter_write(file, &iter, pos, 0);
}
EXPORT_SYMBOL(vfs_write);

ssize_t kernel_read(struct file *file, void *buf, size_t count, loff_t *pos)
{
    struct kvec v = {.iov_base = buf, .iov_len = count};
    struct iov_iter iter;
    iov_iter_kvec(&iter, ITER_DEST, &v, 1, count);
    return vfs_iter_read(file, &iter, pos, 0);
}
EXPORT_SYMBOL(kernel_read);

ssize_t kernel_write(struct file *file, const void *buf, size_t count, loff_t *pos)
{
    struct kvec v = {.iov_base = (void *)buf, .iov_len = count};
    struct iov_iter iter;
    iov_iter_kvec(&iter, ITER_SOURCE, &v, 1, count);
    return vfs_iter_write(file, &iter, pos, 0);
}
EXPORT_SYMBOL(kernel_write);

loff_t vfs_llseek(struct file *file, loff_t offset, int whence)
{
    if (!(file->f_mode & FMODE_LSEEK) || !file->f_op || !file->f_op->llseek) return -ESPIPE;
    return file->f_op->llseek(file, offset, whence);
}
EXPORT_SYMBOL(vfs_llseek);
