/* SPDX-License-Identifier: Apache-2.0 */
#include "../device/internal.h"
#include "internal.h"
#include <linux/errno.h>
#include <linux/major.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>

static void part_release(struct device *dev)
{
    struct block_device *part = dev_to_bdev(dev);
    struct device *whole = disk_to_dev(part->bd_disk);
    if (MAJOR(part->bd_dev) == BLOCK_EXT_MAJOR && bdev_partno(part) >= (unsigned int)part->bd_disk->minors)
        blk_free_ext_minor(MINOR(part->bd_dev));
    kfree(part->bd_meta_info);
    mutex_destroy(&part->bd_holder_lock);
    mutex_destroy(&part->bd_fsfreeze_mutex);
    xa_destroy(&part->bd_mapping->i_pages);
    kfree(container_of(part, struct bdev_inode, bdev));
    put_device(whole);
}

static const struct device_type part_type = {
    .name = "partition",
    .groups = part_attr_groups,
    .release = part_release,
};

static bool part_overlaps(struct gendisk *disk, int exclude, sector_t start, sector_t len)
{
    unsigned long idx;
    struct block_device *part;
    xa_for_each_start(&disk->part_tbl, idx, part, 1) {
        if (idx != (unsigned long)exclude && start < get_start_sect(part) + bdev_nr_sectors(part) &&
            get_start_sect(part) < start + len)
            return true;
    }
    return false;
}

/* open_mutex protects publication and removal. The partition keeps a second
 * reference to the whole disk until its own device has actually been released. */
static int add_partition(struct gendisk *disk, int nr, sector_t start, sector_t length,
                         const struct partition_meta_info *meta)
{
    if (nr <= 0 || nr >= DISK_MAX_PARTS || !length || start >= get_capacity(disk) ||
        length > get_capacity(disk) - start)
        return -EINVAL;
    if (xa_load(&disk->part_tbl, nr))
        return -EBUSY;
    struct bdev_inode *bi = kzalloc(sizeof(*bi), GFP_KERNEL);
    if (!bi)
        return -ENOMEM;
    struct block_device *part = &bi->bdev;
    bdev_init_inode(part);
    struct device *dev = bdev_dev(part);
    device_initialize(dev);
    dev->class = &block_class;
    dev->type = &part_type;
    dev->parent = get_device(disk_to_dev(disk));
    part->bd_disk = disk;
    part->bd_queue = disk->queue;
    part->bd_start_sect = start;
    atomic_set(&part->__bd_flags, nr);
    spin_lock_init(&part->bd_size_lock);
    bdev_set_nr_sectors(part, length);
    mutex_init(&part->bd_holder_lock);
    mutex_init(&part->bd_fsfreeze_mutex);
    int ret;
    if (nr < disk->minors) {
        part->bd_dev = MKDEV(disk->major, disk->first_minor + nr);
    } else {
        ret = blk_alloc_ext_minor();
        if (ret < 0)
            goto fail;
        part->bd_dev = MKDEV(BLOCK_EXT_MAJOR, ret);
    }
    BD_INODE(part)->i_rdev = dev->devt = part->bd_dev;
    ret = -ENOMEM;
    if (meta) {
        part->bd_meta_info = kmalloc(sizeof(*meta), GFP_KERNEL);
        if (!part->bd_meta_info)
            goto fail;
        *part->bd_meta_info = *meta;
    }
    char last = disk->disk_name[strlen(disk->disk_name) - 1];
    ret = dev_set_name(dev, "%s%s%d", disk->disk_name, last >= '0' && last <= '9' ? "p" : "", nr);
    if (ret)
        goto fail;
    ret = xa_insert(&disk->part_tbl, nr, part, GFP_KERNEL);
    if (ret)
        goto fail;
    dev_set_uevent_suppress(dev, dev_get_uevent_suppress(dev->parent));
    ret = device_add(dev);
    if (!ret) {
        dev_set_uevent_suppress(dev, 0);
        return 0;
    }
    xa_erase(&disk->part_tbl, nr);
fail:
    put_device(dev);
    return ret;
}

static void drop_partition(struct block_device *part)
{
    xa_erase(&part->bd_disk->part_tbl, bdev_partno(part));
    bdev_set_nr_sectors(part, 0);
    device_unregister(bdev_dev(part));
}

void blk_drop_partitions(struct gendisk *disk)
{
    unsigned long idx;
    struct block_device *part;
    mutex_lock(&disk->open_mutex);
    xa_for_each_start(&disk->part_tbl, idx, part, 1)
        drop_partition(part);
    mutex_unlock(&disk->open_mutex);
}

int bdev_add_partition(struct gendisk *disk, int nr, sector_t start, sector_t length)
{
    if (!disk_has_partscan(disk))
        return -EINVAL;
    mutex_lock(&disk->open_mutex);
    int ret;
    if (!disk_live(disk))
        ret = -ENXIO;
    else if (start > get_capacity(disk) || length > get_capacity(disk) - start)
        ret = -EINVAL;
    else if (part_overlaps(disk, 0, start, length))
        ret = -EBUSY;
    else
        ret = add_partition(disk, nr, start, length, NULL);
    mutex_unlock(&disk->open_mutex);
    return ret;
}

int bdev_del_partition(struct gendisk *disk, int nr)
{
    if (nr <= 0 || nr >= DISK_MAX_PARTS)
        return -EINVAL;
    mutex_lock(&disk->open_mutex);
    struct block_device *part = xa_load(&disk->part_tbl, nr);
    int ret = !part ? -ENXIO : atomic_read(&part->bd_openers) ? -EBUSY : 0;
    if (!ret)
        drop_partition(part);
    mutex_unlock(&disk->open_mutex);
    return ret;
}

int bdev_resize_partition(struct gendisk *disk, int nr, sector_t start, sector_t length)
{
    if (nr <= 0 || nr >= DISK_MAX_PARTS || !length || start >= get_capacity(disk) ||
        length > get_capacity(disk) - start)
        return -EINVAL;
    mutex_lock(&disk->open_mutex);
    struct block_device *part = xa_load(&disk->part_tbl, nr);
    int ret = !part ? -ENXIO : start != get_start_sect(part) ? -EINVAL :
              part_overlaps(disk, nr, start, length) ? -EBUSY : 0;
    if (!ret) {
        bdev_set_nr_sectors(part, length);
        kobject_uevent(bdev_kobj(part), KOBJ_CHANGE);
    }
    mutex_unlock(&disk->open_mutex);
    return ret;
}

/* Publish the completed snapshot only after the GPT/MBR reader has validated
 * the table. A failed read must not remove a previously usable partition. */
int blk_publish_partition_table(const struct install_disk_state *source,
                                const struct disk_block_partition_cache *cache)
{
    struct block_device_ref ref = {0};
    int ret = block_device_get(source->device, &ref);
    if (ret)
        return ret;
    struct gendisk *disk = ref.device->bd_disk;
    unsigned int scale = bdev_logical_block_size(ref.device) >> SECTOR_SHIFT;
    if (!disk_has_partscan(disk))
        goto put;
    mutex_lock(&disk->open_mutex);
    if (!disk_live(disk) || test_bit(GD_DEAD, &disk->state)) {
        ret = -ENODEV;
        goto out;
    }
    if (disk->open_partitions) {
        ret = -EBUSY;
        goto out;
    }
    for (unsigned int i = 0; i < RELIEFOS_DISK_MAX_PARTITIONS; ++i) {
        const struct disk_block_partition_range *range = &cache->entries[i];
        sector_t start = range->first_lba * scale;
        sector_t length = range->sector_count * scale;
        struct block_device *part = xa_load(&disk->part_tbl, i + 1);
        struct partition_meta_info meta = {0};
        if (range->present && !disk_gpt_guid_empty(range->unique_guid))
            storage_partition_guid_text(range->unique_guid, meta.uuid);
        if (part) {
            if (range->present && get_start_sect(part) == start && bdev_nr_sectors(part) == length &&
                part->bd_meta_info && !memcmp(part->bd_meta_info, &meta, sizeof(meta)))
                continue;
            drop_partition(part);
        }
        if (range->present) {
            ret = add_partition(disk, i + 1, start, length, &meta);
            if (ret)
                break;
        }
    }
    if (!ret)
        clear_bit(GD_NEED_PART_SCAN, &disk->state);
out:
    mutex_unlock(&disk->open_mutex);
put:
    block_device_put(&ref);
    return ret;
}
