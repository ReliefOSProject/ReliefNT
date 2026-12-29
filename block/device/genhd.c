/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/blk-mq.h>
#include <linux/device.h>
#include <linux/export.h>
#include <reliefnt/heap.h>

/* part0 is the registry identity, including for a disk removed while open. */
struct disk_storage {
    struct block_device part0;
    struct block_device_registration registration;
    struct device *parent;
};

static void disk_release(struct gendisk *disk)
{
    struct disk_storage *storage = (struct disk_storage *)disk->part0;
    if (disk->fops && disk->fops->free_disk) disk->fops->free_disk(disk);
    if (storage->parent) put_device(storage->parent);
}

static int init_limits(struct queue_limits *lim)
{
    if (!lim->logical_block_size) lim->logical_block_size = SECTOR_SIZE;
    if (!lim->physical_block_size) lim->physical_block_size = lim->logical_block_size;
    unsigned int size = lim->logical_block_size;
    if (size < SECTOR_SIZE || size > PAGE_SIZE || (size & (size - 1)) ||
        lim->physical_block_size < size ||
        (lim->physical_block_size & (lim->physical_block_size - 1))) return -EINVAL;
    if (lim->io_min < lim->physical_block_size) lim->io_min = lim->physical_block_size;
    lim->alignment_offset &= lim->physical_block_size - 1;
    unsigned int ratio = size >> SECTOR_SHIFT;
    if (!lim->max_hw_sectors) lim->max_hw_sectors = 1024;
    lim->max_hw_sectors -= lim->max_hw_sectors % ratio;
    if (!lim->max_sectors || lim->max_sectors > lim->max_hw_sectors)
        lim->max_sectors = lim->max_hw_sectors;
    if (lim->max_sectors > INT32_MAX / SECTOR_SIZE)
        lim->max_sectors = INT32_MAX / SECTOR_SIZE;
    lim->max_sectors -= lim->max_sectors % ratio;
    return lim->max_sectors ? 0 : -EINVAL;
}

/** @brief Allocate one initially unpublished disk, queue and whole-device identity. */
struct gendisk *__blk_alloc_disk(struct queue_limits *lim, int node, struct lock_class_key *key)
{
    (void)node;
    (void)key;
    struct queue_limits limits = lim ? *lim : (struct queue_limits){0};
    int rc = init_limits(&limits);
    if (rc) return ERR_PTR(rc);
    struct disk_storage *storage = kernel_malloc(sizeof(*storage));
    if (!storage) return ERR_PTR(-ENOMEM);
    *storage = (struct disk_storage){0};
    struct block_device *bdev = &storage->part0;
    struct gendisk *disk = &bdev->disk;
    bdev->references = 1;
    bdev->lookup_generation = 1;
    bdev->bd_disk = disk;
    bdev->bd_queue = &bdev->queue;
    bdev->registration = &storage->registration;
    bdev->release_disk = disk_release;
    disk->queue = bdev->bd_queue;
    disk->queue->disk = disk;
    disk->queue->limits = limits;
    disk->part0 = bdev;
    return disk;
}
EXPORT_SYMBOL(__blk_alloc_disk);

/** @brief Attach the transport tag set before any request is admitted. */
struct gendisk *__blk_mq_alloc_disk(struct blk_mq_tag_set *set, struct queue_limits *lim,
                                  void *queuedata, struct lock_class_key *key)
{
    if (!set || !set->tags) return ERR_PTR(-EINVAL);
    struct gendisk *disk = __blk_alloc_disk(lim, set->numa_node, key);
    if (!IS_ERR(disk)) {
        disk->queue->tag_set = set;
        disk->queue->mq_ops = set->ops;
        disk->queue->queuedata = queuedata;
    }
    return disk;
}
EXPORT_SYMBOL(__blk_mq_alloc_disk);

void set_capacity(struct gendisk *disk, sector_t sectors)
{
    __atomic_store_n(&disk->part0->bd_nr_sectors, sectors, __ATOMIC_RELEASE);
}
EXPORT_SYMBOL(set_capacity);

void set_disk_ro(struct gendisk *disk, bool read_only)
{
    __atomic_store_n(&disk->read_only, read_only, __ATOMIC_RELEASE);
}
EXPORT_SYMBOL(set_disk_ro);

/** @brief Preserve native transport inventory while queue limits supply geometry. */
int block_disk_set_info(struct gendisk *disk, const struct block_device_info *info,
                        const struct block_transport_operations *operations)
{
    if (!disk || !info || !disk->part0 || disk->part0->release_disk != disk_release ||
        disk->diskseq || disk->part0->revoked) return -EINVAL;
    struct disk_storage *storage = (struct disk_storage *)disk->part0;
    storage->registration.info = *info;
    storage->registration.operations = operations;
    if (info->flags & BLOCK_DEVICE_READ_ONLY) set_disk_ro(disk, true);
    if (info->flags & BLOCK_DEVICE_REMOVABLE) disk->flags |= GENHD_FL_REMOVABLE;
    return 0;
}
EXPORT_SYMBOL(block_disk_set_info);

/** @brief Publish the same disk object the driver initialized, pinning its parent. */
int device_add_disk(struct device *parent, struct gendisk *disk, const struct attribute_group **groups)
{
    if (!disk || !disk->part0 || disk->part0->release_disk != disk_release || !disk->fops ||
        !disk->queue || disk->queue != disk->part0->bd_queue || !disk->disk_name[0]) return -EINVAL;
    unsigned int n = 0;
    while (n < DISK_NAME_LEN && disk->disk_name[n]) {
        if (disk->disk_name[n] == '/') return -EINVAL;
        ++n;
    }
    if (n == DISK_NAME_LEN || (n == 1 && disk->disk_name[0] == '.') ||
        (n == 2 && disk->disk_name[0] == '.' && disk->disk_name[1] == '.')) return -EINVAL;
    if (disk->diskseq || disk->part0->revoked) return -EBUSY;
    if ((groups && *groups) || (disk->flags & GENHD_FL_HIDDEN)) return -EOPNOTSUPP;
    struct disk_storage *storage = (struct disk_storage *)disk->part0;
    struct block_device_registration *reg = &storage->registration;
    struct block_device_info *info = &reg->info;
    struct request_queue *q = disk->queue;
    int rc = init_limits(&q->limits);
    if (rc) return rc;
    if (!q->mq_ops && !disk->fops->submit_bio) return -EINVAL;
    unsigned int ratio = queue_logical_block_size(q) >> SECTOR_SHIFT;
    sector_t sectors = get_capacity(disk);
    if (!sectors || sectors % ratio) return -EINVAL;
    if (disk->major) {
        if ((unsigned int)disk->major > 0xfff || (unsigned int)disk->first_minor > MINORMASK ||
            disk->minors <= 0 || (unsigned int)disk->minors > MINORMASK + 1 - disk->first_minor)
            return -EINVAL;
        info->device = new_encode_dev(MKDEV(disk->major, disk->first_minor));
    } else {
        if (disk->minors || disk->first_minor) return -EINVAL;
        if (!info->device) info->device = block_device_allocate_number(info->flags & BLOCK_DEVICE_OPTICAL);
        if (!info->device) return -ENOSPC;
        uint32_t devt = new_decode_dev(info->device);
        disk->major = MAJOR(devt);
        disk->first_minor = MINOR(devt);
        disk->minors = 1;
    }
    disk->part0->bd_dev = new_decode_dev(info->device);
    info->blocks = sectors / ratio;
    info->block_size = queue_logical_block_size(q);
    info->max_blocks = queue_max_sectors(q) / ratio;
    if (disk->flags & GENHD_FL_REMOVABLE) info->flags |= BLOCK_DEVICE_REMOVABLE;
    if (!info->model[0]) __builtin_memcpy(info->model, disk->disk_name, DISK_NAME_LEN);
    reg->context = disk->private_data;
    reg->owner = disk->fops->owner;
    reg->fops = disk->fops;
    reg->mq_ops = q->mq_ops;
    if (parent && !(storage->parent = get_device(parent))) return -ENODEV;
    rc = block_publish_disk(disk->part0, NULL, 0, NULL);
    if (rc && storage->parent) {
        put_device(storage->parent);
        storage->parent = NULL;
    }
    return rc;
}
EXPORT_SYMBOL(device_add_disk);
