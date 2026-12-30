/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_BLKDEV_H
#define RELIEFNT_LINUX_BLKDEV_H
#include <linux/blk_types.h>
#include <linux/bitops.h>
#include <linux/xarray.h>
#include <linux/kdev_t.h>
#include <linux/err.h>
#include <linux/numa.h>
#include <reliefnt/blkdev.h>

#define DISK_NAME_LEN 32
#define DISK_MAX_PARTS 256
#define BDEVNAME_SIZE 32
#define BDEVT_SIZE 10
#define PARTITION_META_INFO_UUIDLTH 37
#define PARTITION_META_INFO_VOLNAMELTH 64
struct partition_meta_info {
    char uuid[PARTITION_META_INFO_UUIDLTH];
    u8 volname[PARTITION_META_INFO_VOLNAMELTH];
};
enum { GENHD_FL_REMOVABLE = 1 << 0, GENHD_FL_HIDDEN = 1 << 1, GENHD_FL_NO_PART = 1 << 2 };
struct io_comp_batch;
int bio_poll(struct bio *bio, struct io_comp_batch *iob, unsigned int flags);
struct device;
struct attribute_group;
struct lock_class_key;
struct gendisk;
struct blk_mq_tag_set;

typedef unsigned int blk_features_t;
#define BLK_FEAT_WRITE_CACHE (1U << 0)
#define BLK_FEAT_FUA (1U << 1)
#define BLK_FEAT_ROTATIONAL (1U << 2)
#define BLK_FEAT_ADD_RANDOM (1U << 3)
#define BLK_FEAT_IO_STAT (1U << 4)
#define BLK_FEAT_STABLE_WRITES (1U << 5)
#define BLK_FEAT_SYNCHRONOUS (1U << 6)
#define BLK_FEAT_NOWAIT (1U << 7)
#define BLK_FEAT_DAX (1U << 8)
#define BLK_FEAT_POLL (1U << 9)
#define BLK_FEAT_ZONED (1U << 10)
#define BLK_FEAT_PCI_P2PDMA (1U << 12)
typedef unsigned int blk_flags_t;
#define BLK_FLAG_MISALIGNED (1u << 1)
struct queue_limits {
    blk_flags_t flags;
    blk_features_t features;
    unsigned int alignment_offset, io_min, io_opt;
    unsigned int logical_block_size, physical_block_size;
    unsigned int max_sectors, max_hw_sectors;
    unsigned int max_segment_size;
    unsigned short max_segments;
    unsigned long seg_boundary_mask;
};
struct request_queue {
    struct queue_limits limits;
    struct gendisk *disk;
    void *queuedata;
    const struct blk_mq_ops *mq_ops;
    struct blk_mq_tag_set *tag_set;
    unsigned int nr_hw_queues;
    struct xarray hctx_table;
    unsigned long nr_requests;
    unsigned int rq_timeout;
};
typedef unsigned int blk_mode_t;
#define BLK_OPEN_READ            (1U << 0)
#define BLK_OPEN_WRITE           (1U << 1)
#define BLK_OPEN_EXCL            (1U << 2)
#define BLK_OPEN_NDELAY          (1U << 3)
#define BLK_OPEN_WRITE_IOCTL     (1U << 4)
#define BLK_OPEN_RESTRICT_WRITES (1U << 5)
#define BLK_OPEN_STRICT_SCAN     (1U << 6)

struct file;
struct inode;
struct blk_holder_ops;
struct file *bdev_file_open_by_dev(dev_t dev, blk_mode_t mode, void *holder,
                                   const struct blk_holder_ops *hops);
int blkdev_issue_flush(struct block_device *bdev);
int sync_blockdev(struct block_device *bdev);
void invalidate_bdev(struct block_device *bdev);
int set_blocksize(struct file *file, int size);
unsigned int block_size(struct block_device *bdev);
struct block_device *I_BDEV(struct inode *inode);
struct block_device *file_bdev(struct file *file);

struct block_device_operations {
    struct module *owner;
    void (*submit_bio)(struct bio *bio);
    int (*open)(struct gendisk *disk, blk_mode_t mode);
    void (*release)(struct gendisk *disk);
    int (*ioctl)(struct block_device *bdev, blk_mode_t mode, unsigned int cmd, unsigned long arg);
    int (*compat_ioctl)(struct block_device *bdev, blk_mode_t mode, unsigned int cmd, unsigned long arg);
    int (*set_read_only)(struct block_device *bdev, bool ro);
    void (*free_disk)(struct gendisk *disk);
    char *(*devnode)(struct gendisk *disk, umode_t *mode);
};
struct gendisk {
    int major, first_minor, minors;
    char disk_name[DISK_NAME_LEN];
    unsigned int flags;
    unsigned long state;
#define GD_NEED_PART_SCAN 0
#define GD_READ_ONLY 1
#define GD_DEAD 2
#define GD_NATIVE_CAPACITY 3
#define GD_ADDED 4
#define GD_SUPPRESS_PART_SCAN 5
#define GD_OWNS_QUEUE 6
    struct request_queue *queue;
    struct xarray part_tbl;
    struct block_device *part0;
    struct kobject *slave_dir;
    struct mutex open_mutex;
    unsigned int open_partitions;
    const struct block_device_operations *fops;
    void *private_data;
    uint64_t diskseq;
};
extern const struct class block_class;
static inline struct device *disk_to_dev(struct gendisk *disk) { return &disk->part0->bd_device; }
static inline struct device *bdev_dev(struct block_device *bdev) { return &bdev->bd_device; }
static inline struct gendisk *dev_to_disk(struct device *dev) { return dev_to_bdev(dev)->bd_disk; }
static inline unsigned int queue_max_segments(const struct request_queue *q)
{
    return q->limits.max_segments;
}
static inline unsigned int queue_max_segment_size(const struct request_queue *q)
{
    return q->limits.max_segment_size;
}
static inline unsigned long queue_segment_boundary(const struct request_queue *q)
{
    return q->limits.seg_boundary_mask;
}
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
static inline unsigned int bdev_partno(const struct block_device *bdev)
{
    return atomic_read(&bdev->__bd_flags) & BD_PARTNO;
}
static inline bool bdev_is_partition(const struct block_device *bdev) { return bdev_partno(bdev); }
static inline bool bdev_test_flag(const struct block_device *bdev, unsigned int flag)
{
    return atomic_read(&bdev->__bd_flags) & flag;
}
static inline void bdev_set_flag(struct block_device *bdev, unsigned int flag)
{
    atomic_or(flag, &bdev->__bd_flags);
}
static inline void bdev_clear_flag(struct block_device *bdev, unsigned int flag)
{
    atomic_andnot(flag, &bdev->__bd_flags);
}
static inline int get_disk_ro(struct gendisk *disk)
{
    return bdev_test_flag(disk->part0, BD_READ_ONLY) || test_bit(GD_READ_ONLY, &disk->state);
}
static inline bool bdev_read_only(const struct block_device *bdev)
{
    return bdev_test_flag(bdev, BD_READ_ONLY) || get_disk_ro(bdev->bd_disk);
}
static inline bool disk_live(struct gendisk *disk)
{
    return device_is_registered(disk_to_dev(disk));
}
struct gendisk *__blk_alloc_disk(struct queue_limits *lim, int node, struct lock_class_key *key);
#define blk_alloc_disk(lim, node) __blk_alloc_disk((lim), (node), NULL)
int device_add_disk(struct device *parent, struct gendisk *disk, const struct attribute_group **groups);
static inline int add_disk(struct gendisk *disk) { return device_add_disk(NULL, disk, NULL); }
void blk_mark_disk_dead(struct gendisk *disk);
void del_gendisk(struct gendisk *disk);
void put_disk(struct gendisk *disk);
void set_capacity(struct gendisk *disk, sector_t sectors);
bool set_capacity_and_notify(struct gendisk *disk, sector_t size);
void set_disk_ro(struct gendisk *disk, bool read_only);
void disk_uevent(struct gendisk *disk, enum kobject_action action);
static inline bool disk_has_partscan(const struct gendisk *disk)
{
    return !(disk->flags & GENHD_FL_NO_PART) && !test_bit(GD_SUPPRESS_PART_SCAN, &disk->state);
}
static inline unsigned int disk_openers(struct gendisk *disk) { return atomic_read(&disk->part0->bd_openers); }
#endif
