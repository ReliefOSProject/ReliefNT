/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_BLOCK_DEVICE_INTERNAL_H
#define RELIEFNT_BLOCK_DEVICE_INTERNAL_H
#include <linux/blkdev.h>
#include <linux/fs.h>

struct bdev_inode {
    struct block_device bdev;
    struct inode vfs_inode;
    struct address_space mapping;
};

static inline struct inode *BD_INODE(struct block_device *bdev)
{
    return bdev->bd_mapping->host;
}

int blk_alloc_ext_minor(void);
void blk_free_ext_minor(unsigned int minor);
void bdev_init_inode(struct block_device *bdev);
void bdev_set_nr_sectors(struct block_device *bdev, sector_t sectors);
blk_mode_t file_to_blk_mode(struct file *file);
int bdev_open(struct block_device *bdev, blk_mode_t mode, void *holder,
              const struct blk_holder_ops *hops, struct file *file);
void bdev_release(struct file *file);
long blkdev_ioctl(struct file *file, unsigned int cmd, unsigned long arg);

struct disk_storage {
    struct bdev_inode part0;
    struct gendisk disk;
    struct request_queue queue;
    struct block_device *next;
    unsigned int users;
    struct block_io_request *requests;
    struct completion *drain;
    unsigned int dispatching;
    uint64_t references, lookup_generation, publish_order;
    struct block_io_stats statistics;
    uint64_t statistics_at;
    bool linked, active;
    struct block_device_info info;
    const struct block_transport_operations *operations;
    struct ida *index_ida;
    int index;
};

static inline struct disk_storage *disk_storage(const struct block_device *bdev)
{
    return container_of(bdev_whole(bdev), struct disk_storage, part0.bdev);
}

extern const struct attribute_group *disk_attr_groups[];
extern const struct attribute_group *part_attr_groups[];
int disk_scan_partitions(struct gendisk *disk, blk_mode_t mode);
int blk_add_partitions(struct gendisk *disk);
void blk_drop_partitions(struct gendisk *disk);
int bdev_add_partition(struct gendisk *disk, int partno, sector_t start, sector_t length);
int bdev_del_partition(struct gendisk *disk, int partno);
int bdev_resize_partition(struct gendisk *disk, int partno, sector_t start, sector_t length);
void disk_release(struct gendisk *disk);
int block_publish_disk(struct block_device *bdev);
#endif
