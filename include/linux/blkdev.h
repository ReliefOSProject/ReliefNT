/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_BLKDEV_H
#define RELIEFNT_LINUX_BLKDEV_H
#include <linux/blk_types.h>
#include <linux/kdev_t.h>
#include <linux/err.h>
#include <linux/numa.h>
#include <reliefnt/blkdev.h>

#define DISK_NAME_LEN 32
enum { GENHD_FL_REMOVABLE = 1 << 0, GENHD_FL_HIDDEN = 1 << 1, GENHD_FL_NO_PART = 1 << 2 };
struct device;
struct attribute_group;
struct lock_class_key;
struct gendisk;
struct blk_mq_tag_set;

typedef unsigned int blk_flags_t;
#define BLK_FLAG_MISALIGNED (1u << 1)
struct queue_limits {
    blk_flags_t flags;
    unsigned int alignment_offset, io_min, io_opt;
    unsigned int logical_block_size, physical_block_size;
    unsigned int max_sectors, max_hw_sectors;
};
struct request_queue {
    struct queue_limits limits;
    struct gendisk *disk;
    void *queuedata;
    const struct blk_mq_ops *mq_ops;
    struct blk_mq_tag_set *tag_set;
    bool tag_busy;
};
struct block_device_operations {
    struct module *owner;
    void (*submit_bio)(struct bio *bio);
    void (*free_disk)(struct gendisk *disk);
};
struct gendisk {
    int major, first_minor, minors;
    char disk_name[DISK_NAME_LEN];
    unsigned int flags;
    bool read_only;
    struct request_queue *queue;
    struct block_device *part0;
    const struct block_device_operations *fops;
    void *private_data;
    uint64_t diskseq;
};
struct block_device {
    uint32_t bd_dev;
    sector_t bd_start_sect, bd_nr_sectors;
    struct gendisk *bd_disk;
    struct request_queue *bd_queue;
    /* The disk, queue and transport share the existing registry lifetime. */
    struct gendisk disk;
    struct request_queue queue;
    struct block_device *next;
    struct block_device *backing;
    struct block_device *mapped;
    const struct block_device_registration *registration;
    void *allocation;
    void (*release_disk)(struct gendisk *disk);
    unsigned int dispatching;
    struct completion *drain;
    uint64_t references,users,serial;
    uint64_t lookup_generation;
    struct block_io_stats statistics;
    struct block_io_request *requests;
    uint64_t statistics_at;
    bool linked,active,revoked,autoclear;
};

static inline struct request_queue *bdev_get_queue(const struct block_device *bdev) { return bdev->bd_queue; }
static inline sector_t bdev_nr_sectors(const struct block_device *bdev) { return __atomic_load_n(&bdev->bd_nr_sectors, __ATOMIC_ACQUIRE); }
static inline uint64_t bdev_nr_bytes(const struct block_device *bdev) { return bdev_nr_sectors(bdev) << SECTOR_SHIFT; }
static inline sector_t get_start_sect(const struct block_device *bdev) { return bdev->bd_start_sect; }
static inline sector_t get_capacity(const struct gendisk *disk) { return bdev_nr_sectors(disk->part0); }
static inline uint32_t disk_devt(const struct gendisk *disk) { return disk->part0->bd_dev; }
static inline unsigned int queue_logical_block_size(const struct request_queue *q)
{
    return q->limits.logical_block_size ? q->limits.logical_block_size : SECTOR_SIZE;
}
static inline unsigned int queue_physical_block_size(const struct request_queue *q) { return q->limits.physical_block_size; }
static inline unsigned int queue_max_hw_sectors(const struct request_queue *q) { return q->limits.max_hw_sectors; }
static inline unsigned int queue_max_sectors(const struct request_queue *q) { return q->limits.max_sectors; }
static inline unsigned int bdev_logical_block_size(const struct block_device *bdev)
{
    return queue_logical_block_size(bdev_get_queue(bdev));
}
static inline unsigned int bdev_physical_block_size(const struct block_device *bdev)
{
    return queue_physical_block_size(bdev_get_queue(bdev));
}
static inline unsigned int queue_io_min(const struct request_queue *q) { return q->limits.io_min; }
static inline unsigned int queue_io_opt(const struct request_queue *q) { return q->limits.io_opt; }
static inline int bdev_io_min(struct block_device *bdev) { return queue_io_min(bdev_get_queue(bdev)); }
static inline int bdev_io_opt(struct block_device *bdev) { return queue_io_opt(bdev_get_queue(bdev)); }

/** @brief Compute byte alignment at a partition start given in 512-byte sectors. */
static inline int queue_limit_alignment_offset(const struct queue_limits *lim, sector_t start)
{
    if (lim->flags & BLK_FLAG_MISALIGNED) return -1;
    unsigned int granularity = lim->io_min > lim->physical_block_size ? lim->io_min : lim->physical_block_size;
    if (granularity < SECTOR_SIZE) return 0;
    uint64_t offset = (start % (granularity >> SECTOR_SHIFT)) << SECTOR_SHIFT;
    return ((uint64_t)granularity + lim->alignment_offset - offset) % granularity;
}
static inline int bdev_alignment_offset(struct block_device *bdev)
{
    return queue_limit_alignment_offset(&bdev_get_queue(bdev)->limits, get_start_sect(bdev));
}
static inline bool bdev_read_only(const struct block_device *bdev)
{
    return (bdev->bd_disk && __atomic_load_n(&bdev->bd_disk->read_only, __ATOMIC_ACQUIRE)) ||
           (bdev->registration && (bdev->registration->info.flags & BLOCK_DEVICE_READ_ONLY)) ||
           __atomic_load_n(&bdev->mapped, __ATOMIC_RELAXED);
}
struct gendisk *__blk_alloc_disk(struct queue_limits *lim, int node, struct lock_class_key *key);
#define blk_alloc_disk(lim, node) __blk_alloc_disk((lim), (node), NULL)
int device_add_disk(struct device *parent, struct gendisk *disk, const struct attribute_group **groups);
static inline int add_disk(struct gendisk *disk) { return device_add_disk(NULL, disk, NULL); }
void del_gendisk(struct gendisk *disk);
void put_disk(struct gendisk *disk);
void set_capacity(struct gendisk *disk, sector_t sectors);
void set_disk_ro(struct gendisk *disk, bool read_only);
static inline int get_disk_ro(struct gendisk *disk) { return bdev_read_only(disk->part0); }
static inline unsigned int disk_openers(struct gendisk *disk) { return disk->part0->users; }
#endif
