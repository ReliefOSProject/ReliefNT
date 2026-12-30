/* SPDX-License-Identifier: Apache-2.0 */
#include "device/internal.h"
#include <linux/blkpg.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/uaccess.h>
#include <linux/file.h>
#include <reliefnt/devfs.h>

static int blkpg_ioctl(struct block_device *bdev, struct blkpg_ioctl_arg __user *arg)
{
    int op;
    void __user *data;
    if (get_user(op, &arg->op) || get_user(data, &arg->data))
        return -EFAULT;
    if (!capable(CAP_SYS_ADMIN))
        return -EACCES;
    struct blkpg_partition part;
    if (copy_from_user(&part, data, sizeof(part)))
        return -EFAULT;
    if (bdev_is_partition(bdev) || part.pno <= 0)
        return -EINVAL;
    struct gendisk *disk = bdev->bd_disk;
    if (op == BLKPG_DEL_PARTITION)
        return bdev_del_partition(disk, part.pno);

    unsigned int logical = bdev_logical_block_size(bdev);
    if (part.start < 0 || part.length <= 0 || part.length > INT64_MAX - part.start ||
        ((part.start | part.length) & (logical - 1)))
        return -EINVAL;
    sector_t start = part.start >> SECTOR_SHIFT;
    sector_t count = part.length >> SECTOR_SHIFT;
    if (start + count > get_capacity(disk))
        return -EINVAL;
    switch (op) {
    case BLKPG_ADD_PARTITION:
        return bdev_add_partition(disk, part.pno, start, count);
    case BLKPG_RESIZE_PARTITION:
        return bdev_resize_partition(disk, part.pno, start, count);
    default:
        return -EINVAL;
    }
}

static int blkdev_bszset(struct file *file, blk_mode_t mode, int __user *arg)
{
    if (!capable(CAP_SYS_ADMIN))
        return -EACCES;
    if (!arg)
        return -EINVAL;
    int size;
    if (get_user(size, arg))
        return -EFAULT;
    if (mode & BLK_OPEN_EXCL)
        return set_blocksize(file, size);
    dev_t dev = file_bdev(file)->bd_dev;
    struct file *exclusive = bdev_file_open_by_dev(dev, mode, &dev, NULL);
    if (IS_ERR(exclusive))
        return -EBUSY;
    int rc = set_blocksize(exclusive, size);
    fput(exclusive);
    return rc;
}

static int blkdev_roset(struct block_device *bdev, unsigned long arg)
{
    if (!capable(CAP_SYS_ADMIN))
        return -EACCES;
    int value;
    if (get_user(value, (int __user *)arg))
        return -EFAULT;
    if (bdev->bd_disk->fops->set_read_only) {
        int ret = bdev->bd_disk->fops->set_read_only(bdev, value != 0);
        if (ret)
            return ret;
    }
    if (value)
        bdev_set_flag(bdev, BD_READ_ONLY);
    else
        bdev_clear_flag(bdev, BD_READ_ONLY);
    return 0;
}

/** @brief Service the block ABI from the open mapping, including partition boundaries. */
long blkdev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct block_device *bdev = file_bdev(file);
    struct gendisk *disk = bdev->bd_disk;
    struct request_queue *queue = bdev_get_queue(bdev);
    blk_mode_t mode = file_to_blk_mode(file);
    int __user *intp = (void __user *)arg;
    switch (cmd) {
    case BLKPG: {
        int rc = blkpg_ioctl(bdev, (struct blkpg_ioctl_arg __user *)arg);
        /* The device must be visible when the successful ioctl returns.
         * The pending generation retries transient allocation failures. */
        if (!rc && devtmpfs_refresh)
            (void)devtmpfs_refresh();
        return rc;
    }
    case BLKGETDISKSEQ:
        return put_user(disk->diskseq, (u64 __user *)arg);
    case BLKGETSIZE:
        return put_user(bdev_nr_sectors(bdev), (unsigned long __user *)arg);
    case BLKGETSIZE64:
        return put_user(bdev_nr_bytes(bdev), (u64 __user *)arg);
    case BLKALIGNOFF:
        return put_user(bdev_alignment_offset(bdev), intp);
    case BLKSSZGET:
        return put_user(bdev_logical_block_size(bdev), intp);
    case BLKBSZSET:
        return blkdev_bszset(file, mode, intp);
    case BLKBSZGET:
        return put_user(block_size(bdev), intp);
    case BLKPBSZGET:
        return put_user(bdev_physical_block_size(bdev), (unsigned int __user *)arg);
    case BLKIOMIN:
        return put_user(bdev_io_min(bdev), intp);
    case BLKIOOPT:
        return put_user(bdev_io_opt(bdev), intp);
    case BLKROTATIONAL:
        return put_user(!!(queue->limits.features & BLK_FEAT_ROTATIONAL), (u16 __user *)arg);
    case BLKDISCARDZEROES:
        return put_user(0, intp);
    case BLKSECTGET: {
        unsigned int n = queue_max_sectors(queue);
        return put_user(n > UINT16_MAX ? UINT16_MAX : n, (u16 __user *)arg);
    }
    case BLKROGET:
        return put_user(!!bdev_read_only(bdev), intp);
    case BLKROSET:
        return blkdev_roset(bdev, arg);
    case BLKRRPART:
        if (!capable(CAP_SYS_ADMIN))
            return -EACCES;
        if (bdev_is_partition(bdev))
            return -EINVAL;
        return disk_scan_partitions(disk, mode);
    case BLKFLSBUF: {
        if (!capable(CAP_SYS_ADMIN))
            return -EACCES;
        int ret = sync_blockdev(bdev);
        if (!ret)
            invalidate_bdev(bdev);
        return ret;
    }
    default:
        return disk->fops->ioctl ? disk->fops->ioctl(bdev, mode, cmd, arg) : -ENOTTY;
    }
}
