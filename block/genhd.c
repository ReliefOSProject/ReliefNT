/* SPDX-License-Identifier: Apache-2.0 */
#include "device/internal.h"
#include "blk-mq.h"
#include <linux/blk-mq.h>
#include <linux/device.h>
#include <linux/idr.h>
#include <linux/major.h>
#include <linux/sprintf.h>
#include <linux/init.h>
#include <linux/export.h>
#include <reliefnt/heap.h>

/* part0 is the registry identity, including for a disk removed while open. */
static atomic64_t diskseq = ATOMIC64_INIT(0);

static int block_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    const struct block_device *bdev = dev_to_bdev(dev);
    int ret = add_uevent_var(env, "DISKSEQ=%llu", (unsigned long long)bdev->bd_disk->diskseq);
    if (!ret && bdev_is_partition(bdev)) {
        ret = add_uevent_var(env, "PARTN=%u", bdev_partno(bdev));
        if (!ret && bdev->bd_meta_info && bdev->bd_meta_info->volname[0])
            ret = add_uevent_var(env, "PARTNAME=%s", bdev->bd_meta_info->volname);
    }
    return ret;
}

const struct class block_class = { .name = "block", .dev_uevent = block_uevent };
static const struct device_type disk_type = { .name = "disk", .groups = disk_attr_groups };
static DEFINE_IDA(sd_index_ida);
static DEFINE_IDA(sr_index_ida);
static DEFINE_IDA(ext_devt_ida);

/* Whole disks without a reserved range and out-of-range partition minors
 * share one number space. The last device reference retires its minor. */
int blk_alloc_ext_minor(void)
{
    int minor = ida_alloc_max(&ext_devt_ida, MINORMASK, GFP_KERNEL);
    return minor == -ENOSPC ? -EBUSY : minor;
}

void blk_free_ext_minor(unsigned int minor)
{
    ida_free(&ext_devt_ida, minor);
}

static int __init genhd_device_init(void)
{
    return class_register(&block_class);
}
subsys_initcall(genhd_device_init);

static void disk_device_release(struct device *dev)
{
    struct disk_storage *storage = disk_storage(dev_to_bdev(dev));
    if (MAJOR(dev->devt) == BLOCK_EXT_MAJOR && !storage->disk.minors)
        blk_free_ext_minor(MINOR(dev->devt));
    if (storage->index_ida)
        ida_free(storage->index_ida, storage->index);
    xa_destroy(&storage->part0.mapping.i_pages);
    xa_destroy(&storage->disk.part_tbl);
    mutex_destroy(&storage->disk.open_mutex);
    kernel_free(storage);
}

/* Keep the sd index until the last reference to the original disk is gone. */
static int alloc_disk_name(struct disk_storage *storage)
{
    struct ida *ids = &sd_index_ida;
    int index = ida_alloc(ids, GFP_KERNEL);
    if (index < 0)
        return index;
    storage->index_ida = ids;
    storage->index = index;
    char suffix[8];
    unsigned int n = 0;
    do {
        suffix[n++] = 'a' + index % 26;
        index = index / 26 - 1;
    } while (index >= 0);
    char *name = storage->disk.disk_name;
    *name++ = 's';
    *name++ = 'd';
    while (n)
        *name++ = suffix[--n];
    *name = 0;
    return 0;
}

void disk_release(struct gendisk *disk)
{
    blk_mq_exit_hctxs(disk->queue);
    if (disk->fops && disk->fops->free_disk) disk->fops->free_disk(disk);
    put_device(disk_to_dev(disk));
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
    if (!lim->max_segments) lim->max_segments = 128;
    if (!lim->max_segment_size) lim->max_segment_size = 65536;
    if (!lim->seg_boundary_mask) lim->seg_boundary_mask = UINT32_MAX;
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
    struct block_device *bdev = &storage->part0.bdev;
    struct gendisk *disk = &storage->disk;
    storage->references = 1;
    storage->lookup_generation = 1;
    bdev_init_inode(bdev);
    bdev->bd_disk = disk;
    bdev->bd_queue = &storage->queue;
    spin_lock_init(&bdev->bd_size_lock);
    mutex_init(&bdev->bd_holder_lock);
    mutex_init(&bdev->bd_fsfreeze_mutex);
    set_bit(GD_OWNS_QUEUE, &disk->state);
    disk->queue = bdev->bd_queue;
    disk->queue->disk = disk;
    disk->queue->limits = limits;
    disk->part0 = bdev;
    mutex_init(&disk->open_mutex);
    xa_init(&disk->part_tbl);
    disk->diskseq = atomic64_inc_return(&diskseq);
    device_initialize(disk_to_dev(disk));
    disk_to_dev(disk)->class = &block_class;
    disk_to_dev(disk)->type = &disk_type;
    disk_to_dev(disk)->release = disk_device_release;
    rc = xa_insert(&disk->part_tbl, 0, bdev, GFP_KERNEL);
    if (rc) {
        put_device(disk_to_dev(disk));
        return ERR_PTR(rc);
    }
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
        disk->queue->queuedata = queuedata;
        int ret = blk_mq_init_hctxs(disk->queue, set);
        if (ret) {
            put_disk(disk);
            return ERR_PTR(ret);
        }
    }
    return disk;
}
EXPORT_SYMBOL(__blk_mq_alloc_disk);

void set_capacity(struct gendisk *disk, sector_t sectors)
{
    bdev_set_nr_sectors(disk->part0, sectors);
}
EXPORT_SYMBOL(set_capacity);

bool set_capacity_and_notify(struct gendisk *disk, sector_t size)
{
    sector_t old = get_capacity(disk);
    set_capacity(disk, size);
    if (old == size || !disk_live(disk) || (disk->flags & GENHD_FL_HIDDEN) || !old || !size)
        return false;
    char *envp[] = { "RESIZE=1", NULL };
    kobject_uevent_env(bdev_kobj(disk->part0), KOBJ_CHANGE, envp);
    return true;
}
EXPORT_SYMBOL_GPL(set_capacity_and_notify);

void set_disk_ro(struct gendisk *disk, bool read_only)
{
    if (read_only ? test_and_set_bit(GD_READ_ONLY, &disk->state) :
                     !test_and_clear_bit(GD_READ_ONLY, &disk->state))
        return;
    char *envp[] = { read_only ? "DISK_RO=1" : "DISK_RO=0", NULL };
    kobject_uevent_env(bdev_kobj(disk->part0), KOBJ_CHANGE, envp);
}
EXPORT_SYMBOL(set_disk_ro);

void disk_uevent(struct gendisk *disk, enum kobject_action action)
{
    struct block_device *part;
    unsigned long index;
    xa_for_each(&disk->part_tbl, index, part)
        kobject_uevent(bdev_kobj(part), action);
}
EXPORT_SYMBOL_GPL(disk_uevent);

/** @brief Preserve native transport inventory while queue limits supply geometry. */
int block_disk_set_info(struct gendisk *disk, const struct block_device_info *info,
                        const struct block_transport_operations *operations)
{
    if (!disk || !info || !disk->part0 || disk_to_dev(disk)->type != &disk_type ||
        test_bit(GD_ADDED, &disk->state) || test_bit(GD_DEAD, &disk->state)) return -EINVAL;
    struct disk_storage *storage = disk_storage(disk->part0);
    if ((info->flags & BLOCK_DEVICE_OPTICAL) && !storage->index_ida) {
        int index = ida_alloc_max(&sr_index_ida, 32767, GFP_KERNEL);
        if (index < 0)
            return index;
        storage->index_ida = &sr_index_ida;
        storage->index = index;
        disk->major = SCSI_CDROM_MAJOR;
        disk->first_minor = index;
        disk->minors = 1;
        snprintf(disk->disk_name, DISK_NAME_LEN, "sr%d", index);
    }
    if (!disk->disk_name[0] && !storage->index_ida &&
        (info->transport == BLOCK_TRANSPORT_USB || info->transport == BLOCK_TRANSPORT_AHCI ||
         info->transport == BLOCK_TRANSPORT_IDE_PIO)) {
        int ret = alloc_disk_name(storage);
        if (ret)
            return ret;
    }
    storage->info = *info;
    storage->operations = operations;
    if (info->flags & BLOCK_DEVICE_OPTICAL)
        disk->flags |= GENHD_FL_NO_PART;
    if (info->flags & BLOCK_DEVICE_READ_ONLY) set_disk_ro(disk, true);
    if (info->flags & BLOCK_DEVICE_REMOVABLE) disk->flags |= GENHD_FL_REMOVABLE;
    return 0;
}
EXPORT_SYMBOL(block_disk_set_info);

/** @brief Publish the same disk object the driver initialized, pinning its parent. */
int device_add_disk(struct device *parent, struct gendisk *disk, const struct attribute_group **groups)
{
    if (!disk || !disk->part0 || disk_to_dev(disk)->type != &disk_type || !disk->fops ||
        !disk->queue || disk->queue != disk->part0->bd_queue || !disk->disk_name[0]) return -EINVAL;
    unsigned int n = 0;
    while (n < DISK_NAME_LEN && disk->disk_name[n]) {
        if (disk->disk_name[n] == '/') return -EINVAL;
        ++n;
    }
    if (n == DISK_NAME_LEN || (n == 1 && disk->disk_name[0] == '.') ||
        (n == 2 && disk->disk_name[0] == '.' && disk->disk_name[1] == '.')) return -EINVAL;
    if (test_bit(GD_ADDED, &disk->state) || test_bit(GD_DEAD, &disk->state)) return -EBUSY;
    if (disk->flags & GENHD_FL_HIDDEN) return -EOPNOTSUPP;
    struct disk_storage *storage = disk_storage(disk->part0);
    struct block_device_info *info = &storage->info;
    struct request_queue *q = disk->queue;
    int rc = init_limits(&q->limits);
    if (rc) return rc;
    if (!q->mq_ops && !disk->fops->submit_bio) return -EINVAL;
    if (disk->fops->submit_bio) bdev_set_flag(disk->part0, BD_HAS_SUBMIT_BIO);
    unsigned int ratio = queue_logical_block_size(q) >> SECTOR_SHIFT;
    sector_t sectors = get_capacity(disk);
    if (sectors % ratio) return -EINVAL;
    if (disk->major) {
        if (disk->minors > DISK_MAX_PARTS)
            disk->minors = DISK_MAX_PARTS;
        if ((unsigned int)disk->major > 0xfff || (unsigned int)disk->first_minor > MINORMASK ||
            disk->minors <= 0 || (unsigned int)disk->minors > MINORMASK + 1 - disk->first_minor)
            return -EINVAL;
    } else {
        if (disk->minors)
            return -EINVAL;
        int minor = blk_alloc_ext_minor();
        if (minor < 0)
            return minor;
        disk->major = BLOCK_EXT_MAJOR;
        disk->first_minor = minor;
    }
    disk->part0->bd_dev = MKDEV(disk->major, disk->first_minor);
    info->device = new_encode_dev(disk->part0->bd_dev);
    BD_INODE(disk->part0)->i_rdev = disk->part0->bd_dev;
    if (!info->transport) {
        if (!(q->limits.features & BLK_FEAT_WRITE_CACHE))
            info->flags |= BLOCK_DEVICE_WRITE_THROUGH;
        if (!get_disk_ro(disk) && q->mq_ops && q->mq_ops->poll && q->mq_ops->timeout)
            info->flags |= BLOCK_DEVICE_SWAP_SAFE;
    }
    info->blocks = sectors / ratio;
    info->block_size = queue_logical_block_size(q);
    info->max_blocks = queue_max_sectors(q) / ratio;
    if (disk->flags & GENHD_FL_REMOVABLE) info->flags |= BLOCK_DEVICE_REMOVABLE;
    if (!info->model[0]) __builtin_memcpy(info->model, disk->disk_name, DISK_NAME_LEN);
    struct device *dev = disk_to_dev(disk);
    dev->parent = parent;
    dev->devt = disk->part0->bd_dev;
    dev->groups = groups;
    dev_set_uevent_suppress(dev, 1);
    rc = dev_set_name(dev, "%s", disk->disk_name);
    if (!rc)
        rc = device_add(dev);
    if (rc)
        return rc;
    rc = block_publish_disk(disk->part0);
    if (rc)
        device_del(dev);
    else {
        set_bit(GD_ADDED, &disk->state);
        (void)blk_add_partitions(disk);
        dev_set_uevent_suppress(dev, 0);
        disk_uevent(disk, KOBJ_ADD);
    }
    return rc;
}
EXPORT_SYMBOL(device_add_disk);
