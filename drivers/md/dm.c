/* SPDX-License-Identifier: Apache-2.0 */
#include "dm.h"
#include <linux/completion.h>
#include <linux/export.h>
#include <linux/workqueue.h>

#define DM_MAJOR 253

LIST_HEAD(dm_devices);
DEFINE_MUTEX(dm_mutex);
static DEFINE_IDA(dm_minors);
static void dm_deferred_remove(struct work_struct *work);
static DECLARE_WORK(deferred_work, dm_deferred_remove);

struct gendisk *dm_disk(struct mapped_device *md)
{
    return md->disk;
}
EXPORT_SYMBOL_GPL(dm_disk);

static int dm_blk_open(struct gendisk *disk, blk_mode_t mode)
{
    (void)mode;
    struct mapped_device *md = disk->private_data;
    if (md->deleting)
        return -ENXIO;
    atomic_inc(&md->open_count);
    return 0;
}

static void dm_blk_close(struct gendisk *disk)
{
    struct mapped_device *md = disk->private_data;
    if (atomic_dec_and_test(&md->open_count) && md->deferred_remove)
        schedule_work(&deferred_work);
}

void dm_event(struct mapped_device *md)
{
    ++md->event_nr;
    wake_up_interruptible(&md->eventq);
}

static void dm_end_io(struct bio *bio)
{
    complete(bio->bi_private);
}

/* A target either completes its clone or returns a remapped bio. Wait for a
 * submitted clone before its vector view or the live table can be retired. */
static int dm_map_bio(struct dm_target *ti, struct bio *clone)
{
    DECLARE_COMPLETION_ONSTACK(done);
    clone->bi_private = &done;
    clone->bi_end_io = dm_end_io;
    switch (ti->type->map(ti, clone)) {
    case DM_MAPIO_REMAPPED:
        if (!clone->bi_bdev || clone->bi_bdev->bd_disk == ti->table->md->disk)
            return -EIO;
        (void)submit_bio_wait(clone);
        break;
    case DM_MAPIO_SUBMITTED:
        wait_for_completion(&done);
        break;
    case DM_MAPIO_REQUEUE:
    case DM_MAPIO_DELAY_REQUEUE:
        return -EAGAIN;
    default:
        return -EIO;
    }
    if (ti->type->end_io) {
        int ret = ti->type->end_io(ti, clone, &clone->bi_status);
        if (ret == DM_ENDIO_REQUEUE || ret == DM_ENDIO_DELAY_REQUEUE)
            return -EAGAIN;
        if (ret != DM_ENDIO_DONE)
            return -EIO;
    }
    return blk_status_to_errno(clone->bi_status);
}

static int dm_process_bio(struct dm_table *table, struct bio *bio)
{
    if (bio_op(bio) == REQ_OP_FLUSH) {
        struct dm_dev_internal *entry;
        list_for_each_entry(entry, &table->devices, list) {
            struct bio flush;
            bio_init(&flush, entry->dm_dev.bdev, NULL, 0, REQ_OP_FLUSH);
            int ret = submit_bio_wait(&flush);
            if (ret)
                return ret;
        }
        return 0;
    }
    struct bvec_iter iter = bio->bi_iter;
    while (iter.bi_size) {
        struct dm_target *ti = dm_table_find_target(table, iter.bi_sector);
        if (!ti)
            return -EIO;
        sector_t sectors = ti->len - dm_target_offset(ti, iter.bi_sector);
        if (ti->max_io_len && sectors > ti->max_io_len)
            sectors = ti->max_io_len;
        if (sectors > (iter.bi_size >> SECTOR_SHIFT))
            sectors = iter.bi_size >> SECTOR_SHIFT;
        if (!sectors)
            return -EINVAL;
        struct bio clone;
        bio_init(&clone, bio->bi_bdev, bio->bi_io_vec, bio->bi_max_vecs, bio->bi_opf);
        clone.bi_vcnt = bio->bi_vcnt;
        clone.bi_iter = iter;
        clone.bi_iter.bi_size = sectors << SECTOR_SHIFT;
        int rc = dm_map_bio(ti, &clone);
        if (rc)
            return rc;
        bio_advance_iter(bio, &iter, sectors << SECTOR_SHIFT);
    }
    return 0;
}

static void dm_submit_bio(struct bio *bio)
{
    struct mapped_device *md = bio->bi_bdev->bd_disk->private_data;
    mutex_lock(&md->suspend_lock);
    int rc = md->deleting || !md->map ? -EIO :
             md->suspended ? -EAGAIN : dm_process_bio(md->map, bio);
    mutex_unlock(&md->suspend_lock);
    bio->bi_status = errno_to_blk_status(rc);
    bio_endio(bio);
}

static void dm_free_disk(struct gendisk *disk)
{
    struct mapped_device *md = disk->private_data;
    dm_table_destroy(md->inactive);
    dm_table_destroy(md->map);
    mutex_destroy(&md->suspend_lock);
    ida_free(&dm_minors, disk->first_minor);
    kfree(md);
}

static const struct block_device_operations dm_blk_dops = {
    .open = dm_blk_open,
    .release = dm_blk_close,
    .submit_bio = dm_submit_bio,
    .free_disk = dm_free_disk,
};

/* Only active tables can dispatch bios. Check again at activation because
 * another device may have exchanged its own table after this one was loaded. */
static bool depends_on(struct dm_table *table, struct mapped_device *md, unsigned int depth)
{
    if (!table)
        return false;
    if (depth > 32)
        return true;
    struct dm_dev_internal *entry;
    list_for_each_entry(entry, &table->devices, list) {
        struct gendisk *disk = entry->dm_dev.bdev->bd_disk;
        if (disk == md->disk)
            return true;
        if (disk->fops == &dm_blk_dops) {
            struct mapped_device *lower = disk->private_data;
            if (depends_on(lower->map, md, depth + 1))
                return true;
        }
    }
    return false;
}

bool dm_table_depends_on(struct dm_table *table, struct mapped_device *md)
{
    return depends_on(table, md, 0);
}

int dm_create(int minor, struct mapped_device **result)
{
    int id = minor == DM_ANY_MINOR ?
        ida_alloc_max(&dm_minors, MINORMASK, GFP_KERNEL) :
        ida_alloc_range(&dm_minors, minor, minor, GFP_KERNEL);
    if (id < 0)
        return minor != DM_ANY_MINOR && id == -ENOSPC ? -EBUSY : id;
    struct mapped_device *md = kzalloc(sizeof(*md), GFP_KERNEL);
    if (!md) {
        ida_free(&dm_minors, id);
        return -ENOMEM;
    }
    struct queue_limits lim = { .features = BLK_FEAT_WRITE_CACHE };
    struct gendisk *disk = blk_alloc_disk(&lim, NUMA_NO_NODE);
    if (IS_ERR(disk)) {
        ida_free(&dm_minors, id);
        kfree(md);
        return PTR_ERR(disk);
    }
    md->disk = disk;
    mutex_init(&md->suspend_lock);
    init_waitqueue_head(&md->eventq);
    atomic_set(&md->open_count, 0);
    disk->private_data = md;
    disk->major = DM_MAJOR;
    disk->first_minor = id;
    disk->minors = 1;
    disk->flags |= GENHD_FL_NO_PART;
    disk->fops = &dm_blk_dops;
    snprintf(disk->disk_name, DISK_NAME_LEN, "dm-%d", id);
    *result = md;
    return 0;
}

/** @brief Remove the name first. The disk release callback owns both tables. */
void dm_destroy(struct mapped_device *md)
{
    md->deleting = true;
    list_del_init(&md->list);
    dm_event(md);
    del_gendisk(md->disk);
    put_disk(md->disk);
}

static void dm_deferred_remove(struct work_struct *work)
{
    (void)work;
    mutex_lock(&dm_mutex);
    struct mapped_device *md, *next;
    list_for_each_entry_safe(md, next, &dm_devices, list)
        if (md->deferred_remove && !atomic_read(&md->open_count))
            dm_destroy(md);
    mutex_unlock(&dm_mutex);
}

int dm_suspend(struct mapped_device *md, unsigned int flags)
{
    (void)flags;
    mutex_lock(&md->suspend_lock);
    if (!md->suspended) {
        struct dm_table *table = md->map;
        if (table) {
            for (unsigned int i = 0; i < table->num_targets; ++i) {
                struct dm_target *ti = &table->targets[i];
                if (ti->type->presuspend)
                    ti->type->presuspend(ti);
            }
        }
        md->suspended = true;
        if (table) {
            for (unsigned int i = 0; i < table->num_targets; ++i) {
                struct dm_target *ti = &table->targets[i];
                if (ti->type->postsuspend)
                    ti->type->postsuspend(ti);
            }
        }
    }
    mutex_unlock(&md->suspend_lock);
    return 0;
}

int dm_resume(struct mapped_device *md)
{
    struct dm_table *table = md->inactive ? md->inactive : md->map;
    if (!table || dm_table_depends_on(table, md))
        return -EINVAL;
    if (!md->suspended && md->inactive)
        dm_suspend(md, 0);
    struct dm_table *old = NULL;
    mutex_lock(&md->suspend_lock);
    for (unsigned int i = 0; i < table->num_targets; ++i) {
        struct dm_target *ti = &table->targets[i];
        if (ti->type->preresume) {
            int rc = ti->type->preresume(ti);
            if (rc) {
                mutex_unlock(&md->suspend_lock);
                return rc;
            }
        }
    }
    if (md->inactive) {
        old = md->map;
        md->map = md->inactive;
        md->inactive = NULL;
        set_capacity(md->disk, dm_table_get_size(md->map));
        set_disk_ro(md->disk, !(md->map->mode & BLK_OPEN_WRITE));
        invalidate_bdev(md->disk->part0);
    }
    for (unsigned int i = 0; i < table->num_targets; ++i) {
        struct dm_target *ti = &table->targets[i];
        if (ti->type->resume)
            ti->type->resume(ti);
    }
    md->suspended = false;
    mutex_unlock(&md->suspend_lock);
    dm_table_destroy(old);
    dm_event(md);
    kobject_uevent(bdev_kobj(md->disk->part0), KOBJ_CHANGE);
    return 0;
}

static int __init dm_init(void)
{
    int rc = dm_target_init();
    return rc ? rc : dm_ioctl_init();
}
device_initcall(dm_init);
