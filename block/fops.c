/* SPDX-License-Identifier: Apache-2.0 */
#include "device/internal.h"
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/uio.h>
#include <reliefnt/syscall_internal.h>

blk_mode_t file_to_blk_mode(struct file *file)
{
    blk_mode_t mode = 0;
    if (file->f_mode & FMODE_READ) mode |= BLK_OPEN_READ;
    if (file->f_mode & FMODE_WRITE) mode |= BLK_OPEN_WRITE;
    if (file->private_data || (file->f_flags & LINUX_O_EXCL)) mode |= BLK_OPEN_EXCL;
    if (file->f_flags & LINUX_O_NONBLOCK) mode |= BLK_OPEN_NDELAY;
    if ((file->f_flags & LINUX_O_ACCMODE) == LINUX_O_ACCMODE)
        mode |= BLK_OPEN_WRITE_IOCTL;
    return mode;
}

static int blkdev_open(struct inode *inode, struct file *file)
{
    struct device *dev = class_find_device_by_devt(&block_class, inode->i_rdev);
    if (!dev)
        return -ENXIO;
    blk_mode_t mode = file_to_blk_mode(file);
    int ret = bdev_open(dev_to_bdev(dev), mode, mode & BLK_OPEN_EXCL ? file : NULL, NULL, file);
    if (ret)
        put_device(dev);
    else
        file->f_mode |= FMODE_OPENED | FMODE_ATOMIC_POS | FMODE_CAN_READ | FMODE_CAN_WRITE;
    return ret;
}

static int blkdev_release(struct inode *inode, struct file *file)
{
    (void)inode;
    if (!IS_ERR(file->private_data))
        bdev_release(file);
    return 0;
}

static loff_t blkdev_llseek(struct file *file, loff_t offset, int whence)
{
    loff_t end = bdev_nr_bytes(file_bdev(file));
    switch (whence) {
    case SEEK_SET: break;
    case SEEK_CUR:
        if (__builtin_add_overflow(file->f_pos, offset, &offset))
            return -EINVAL;
        break;
    case SEEK_END:
        if (__builtin_add_overflow(end, offset, &offset))
            return -EINVAL;
        break;
    case SEEK_DATA:
    case SEEK_HOLE:
        if (offset >= end) return -ENXIO;
        if (whence == SEEK_HOLE) offset = end;
        break;
    default: return -EINVAL;
    }
    if (offset < 0 || offset > end)
        return -EINVAL;
    return file->f_pos = offset;
}

static ssize_t blkdev_iter(struct kiocb *iocb, struct iov_iter *iter, bool write)
{
    struct block_device *bdev = file_bdev(iocb->ki_filp);
    if (!device_is_registered(bdev_dev(bdev)))
        return -ENODEV;
    if (write && bdev_read_only(bdev))
        return -EPERM;
    if (!iov_iter_count(iter))
        return 0;
    if (iocb->ki_pos < 0)
        return -EINVAL;
    loff_t size = bdev_nr_bytes(bdev);
    if (iocb->ki_pos >= size)
        return write ? -ENOSPC : 0;
    if (write && (iocb->ki_flags & (IOCB_NOWAIT | IOCB_DIRECT)) == IOCB_NOWAIT)
        return -EOPNOTSUPP;

    size_t initial = iov_iter_count(iter);
    iov_iter_truncate(iter, size - iocb->ki_pos);
    size_t tail = initial - iov_iter_count(iter);
    ssize_t result = task_file_iter(iocb, iter, write, bdev);
    iov_iter_reexpand(iter, iov_iter_count(iter) + tail);
    return result;
}

static ssize_t blkdev_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
    return blkdev_iter(iocb, to, false);
}

static ssize_t blkdev_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
    return blkdev_iter(iocb, from, true);
}

static int blkdev_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
    (void)start;
    (void)end;
    (void)datasync;
    return blkdev_issue_flush(file_bdev(file));
}

const struct file_operations def_blk_fops = {
    .fsync = blkdev_fsync,
    .read_iter = blkdev_read_iter,
    .write_iter = blkdev_write_iter,
    .open = blkdev_open,
    .release = blkdev_release,
    .llseek = blkdev_llseek,
    .unlocked_ioctl = blkdev_ioctl,
};
