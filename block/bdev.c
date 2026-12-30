/* SPDX-License-Identifier: Apache-2.0 */
#include "device/internal.h"
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/stat.h>
#include <linux/mm.h>
#include <linux/file.h>
#include <reliefnt/devfs.h>

static void set_init_blocksize(struct block_device *bdev)
{
    unsigned int size = bdev_logical_block_size(bdev);
    while (size < PAGE_SIZE && !(bdev_nr_bytes(bdev) & size))
        size <<= 1;
    BD_INODE(bdev)->i_blkbits = __builtin_ctz(size);
}

unsigned int block_size(struct block_device *bdev)
{
    return 1U << BD_INODE(bdev)->i_blkbits;
}
EXPORT_SYMBOL(block_size);

int set_blocksize(struct file *file, int size)
{
    struct block_device *bdev = file_bdev(file);
    if (size < (int)bdev_logical_block_size(bdev) || size > (int)PAGE_SIZE ||
        (size & (size - 1)) || !file->private_data)
        return -EINVAL;
    if (block_size(bdev) != (unsigned int)size) {
        int rc = sync_blockdev(bdev);
        if (rc)
            return rc;
        BD_INODE(bdev)->i_blkbits = __builtin_ctz((unsigned int)size);
        invalidate_bdev(bdev);
    }
    return 0;
}
EXPORT_SYMBOL(set_blocksize);

struct block_device *I_BDEV(struct inode *inode)
{
    return &container_of(inode, struct bdev_inode, vfs_inode)->bdev;
}
EXPORT_SYMBOL(I_BDEV);

struct block_device *file_bdev(struct file *file)
{
    return I_BDEV(file->f_mapping->host);
}
EXPORT_SYMBOL(file_bdev);

/** @brief Give every whole device and partition its own canonical mapping. */
void bdev_init_inode(struct block_device *bdev)
{
    struct bdev_inode *bi = container_of(bdev, struct bdev_inode, bdev);
    struct inode *inode = &bi->vfs_inode;
    inode->i_mode = S_IFBLK;
    inode->i_blkbits = SECTOR_SHIFT;
    inode->i_mapping = bdev->bd_mapping = &bi->mapping;
    bi->mapping.host = inode;
    xa_init(&bi->mapping.i_pages);
}

void bdev_set_nr_sectors(struct block_device *bdev, sector_t sectors)
{
    unsigned long flags;
    spin_lock_irqsave(&bdev->bd_size_lock, flags);
    __atomic_store_n(&bdev->bd_nr_sectors, sectors, __ATOMIC_RELEASE);
    i_size_write(BD_INODE(bdev), sectors << SECTOR_SHIFT);
    spin_unlock_irqrestore(&bdev->bd_size_lock, flags);
}

/* Exclusive partitions may coexist on a disk. A whole-device holder excludes
 * them all, and the last partition relinquishes the whole-device marker. */
static char partition_holder;

static int claim_bdev(struct block_device *bdev, void *holder, const struct blk_holder_ops *ops)
{
    struct block_device *whole = bdev_whole(bdev);
    if (!holder || (bdev->bd_holder && bdev->bd_holder != holder))
        return -EBUSY;
    if (bdev != whole) {
        if (whole->bd_holder && whole->bd_holder != &partition_holder)
            return -EBUSY;
        whole->bd_holder = &partition_holder;
        ++whole->bd_holders;
    }
    bdev->bd_holder = holder;
    bdev->bd_holder_ops = ops;
    ++bdev->bd_holders;
    return 0;
}

static void release_claim(struct block_device *bdev)
{
    struct block_device *whole = bdev_whole(bdev);
    if (bdev != whole && !--whole->bd_holders)
        whole->bd_holder = NULL;
    if (!--bdev->bd_holders) {
        bdev->bd_holder = NULL;
        bdev->bd_holder_ops = NULL;
    }
}

/** @brief Retain both the exact device and the disk driver until final file release. */
int bdev_open(struct block_device *bdev, blk_mode_t mode, void *holder,
              const struct blk_holder_ops *hops, struct file *file)
{
    struct gendisk *disk = bdev->bd_disk;
    struct block_device_ref ref = {0};
    int ret = block_device_retain(disk->part0, &ref);
    if (ret)
        return ret;
    mutex_lock(&disk->open_mutex);
    if (!disk_live(disk) || test_bit(GD_DEAD, &disk->state) ||
        xa_load(&disk->part_tbl, bdev_partno(bdev)) != bdev) {
        ret = -ENXIO;
        goto out;
    }
    if ((mode & BLK_OPEN_WRITE) && bdev_read_only(bdev)) {
        ret = -EACCES;
        goto out;
    }
    if ((mode & BLK_OPEN_WRITE && (bdev->bd_writers < 0 || disk->part0->bd_writers < 0)) ||
        (mode & BLK_OPEN_RESTRICT_WRITES && (!holder || bdev->bd_writers > 0))) {
        ret = -EBUSY;
        goto out;
    }
    if (holder) {
        ret = claim_bdev(bdev, holder, hops);
        if (ret)
            goto out;
    }
    if (disk->fops->open) {
        ret = disk->fops->open(disk, mode);
        if (ret) {
            if (holder)
                release_claim(bdev);
            goto out;
        }
    }
    if (!atomic_read(&bdev->bd_openers))
        set_init_blocksize(bdev);
    if (bdev_is_partition(bdev) && !atomic_read(&bdev->bd_openers)) {
        if (!atomic_read(&disk->part0->bd_openers))
            set_init_blocksize(disk->part0);
        ++disk->open_partitions;
        atomic_inc(&disk->part0->bd_openers);
    }
    atomic_inc(&bdev->bd_openers);
    file->f_mode |= FMODE_CAN_ODIRECT;
    if (mode & BLK_OPEN_RESTRICT_WRITES) {
        --bdev->bd_writers;
        file->f_mode |= FMODE_WRITE_RESTRICTED;
    } else if (mode & BLK_OPEN_WRITE) {
        ++bdev->bd_writers;
    }
    file->private_data = holder;
    file->f_mapping = bdev->bd_mapping;
out:
    mutex_unlock(&disk->open_mutex);
    if (ret)
        block_device_put(&ref);
    return ret;
}

void bdev_release(struct file *file)
{
    struct block_device *bdev = file_bdev(file);
    struct gendisk *disk = bdev->bd_disk;
    struct block_device_ref ref = { .device = disk->part0 };
    mutex_lock(&disk->open_mutex);
    if (file->private_data)
        release_claim(bdev);
    if (file->f_mode & FMODE_WRITE_RESTRICTED)
        ++bdev->bd_writers;
    else if (file->f_mode & FMODE_WRITE)
        --bdev->bd_writers;
    if (atomic_dec_and_test(&bdev->bd_openers) && bdev_is_partition(bdev)) {
        --disk->open_partitions;
        atomic_dec(&disk->part0->bd_openers);
    }
    if (disk->fops->release)
        disk->fops->release(disk);
    file->private_data = NULL;
    file->f_mapping = NULL;
    mutex_unlock(&disk->open_mutex);
    put_device(bdev_dev(bdev));
    block_device_put(&ref);
}

/** @brief Open an internal block file with a stable device reference and optional claim. */
struct file *bdev_file_open_by_dev(dev_t dev, blk_mode_t mode, void *holder,
                                   const struct blk_holder_ops *hops)
{
    struct device *device = class_find_device_by_devt(&block_class, dev);
    if (!device)
        return ERR_PTR(-ENXIO);
    struct block_device *bdev = dev_to_bdev(device);
    int flags = (mode & BLK_OPEN_NDELAY ? O_NONBLOCK : 0) | O_LARGEFILE;
    if ((mode & (BLK_OPEN_READ | BLK_OPEN_WRITE)) == (BLK_OPEN_READ | BLK_OPEN_WRITE))
        flags |= O_RDWR;
    else if (mode & BLK_OPEN_WRITE_IOCTL)
        flags |= O_ACCMODE;
    else if (mode & BLK_OPEN_WRITE)
        flags |= O_WRONLY;
    if (holder)
        mode |= BLK_OPEN_EXCL;

    struct file *file = alloc_file_pseudo_noaccount(BD_INODE(bdev), NULL, "", flags, &def_blk_fops);
    if (IS_ERR(file)) {
        put_device(device);
        return file;
    }
    int ret = bdev_open(bdev, mode, holder, hops, file);
    if (ret) {
        file->private_data = ERR_PTR(ret);
        fput(file);
        put_device(device);
        return ERR_PTR(ret);
    }
    return file;
}
EXPORT_SYMBOL(bdev_file_open_by_dev);
