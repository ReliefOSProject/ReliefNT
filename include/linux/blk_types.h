/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_BLK_TYPES_H
#define RELIEFNT_LINUX_BLK_TYPES_H
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>

typedef unsigned int blk_qc_t;
#define BLK_QC_T_NONE (-1U)
typedef uint32_t blk_opf_t;
typedef uint8_t blk_status_t;
#define SECTOR_SHIFT 9
#define SECTOR_SIZE 512u
#define REQ_OP_BITS 8
#define REQ_OP_MASK 0xffU
enum req_op {
    REQ_OP_READ = 0, REQ_OP_WRITE = 1, REQ_OP_FLUSH = 2, REQ_OP_DISCARD = 3,
    REQ_OP_SECURE_ERASE = 5, REQ_OP_WRITE_ZEROES = 9,
};
#define REQ_SYNC (1U << 11)
#define REQ_META (1U << 12)
#define REQ_FUA (1U << 17)
#define REQ_PREFLUSH (1U << 18)
#define REQ_NOWAIT (1U << 21)
#define REQ_POLLED (1U << 22)
#define REQ_ALLOC_CACHE (1U << 23)
#define REQ_SWAP (1U << 24)
#define REQ_DRV (1U << 25)
#define REQ_FS_PRIVATE (1U << 26)
#define REQ_ATOMIC (1U << 27)
#define REQ_NOUNMAP (1U << 28)

#define BLK_STS_OK 0
#define BLK_STS_NOTSUPP 1
#define BLK_STS_TIMEOUT 2
#define BLK_STS_NOSPC 3
#define BLK_STS_TRANSPORT 4
#define BLK_STS_TARGET 5
#define BLK_STS_RESV_CONFLICT 6
#define BLK_STS_MEDIUM 7
#define BLK_STS_PROTECTION 8
#define BLK_STS_RESOURCE 9
#define BLK_STS_IOERR 10
#define BLK_STS_DM_REQUEUE 11
#define BLK_STS_AGAIN 12
#define BLK_STS_DEV_RESOURCE 13
#define BLK_STS_ZONE_OPEN_RESOURCE 14
#define BLK_STS_ZONE_ACTIVE_RESOURCE 15
#define BLK_STS_OFFLINE 16
#define BLK_STS_DURATION_LIMIT 17
#define BLK_STS_INVAL 19

static inline int blk_status_to_errno(blk_status_t status)
{
    static const int errors[] = {
        0, -EOPNOTSUPP, -ETIMEDOUT, -ENOSPC, -ENOLINK, -EREMOTEIO,
        -EBADE, -ENODATA, -EILSEQ, -ENOMEM, -EIO, -EREMCHG, -EAGAIN,
        -EBUSY, -ETOOMANYREFS, -EOVERFLOW, -ENODEV, -ETIME, -EIO, -EINVAL,
    };
    return status < sizeof(errors) / sizeof(*errors) ? errors[status] : -EIO;
}
static inline blk_status_t errno_to_blk_status(int error)
{
    for (blk_status_t i = 0; i <= BLK_STS_INVAL; ++i)
        if (blk_status_to_errno(i) == error)
            return i;
    return BLK_STS_IOERR;
}
static inline bool op_is_write(blk_opf_t op) { return op & 1; }
struct bio;
struct gendisk;
struct request_queue;

#define BD_PARTNO 255
#define BD_READ_ONLY (1U << 8)
#define BD_WRITE_HOLDER (1U << 9)
#define BD_HAS_SUBMIT_BIO (1U << 10)
#define BD_RO_WARNED (1U << 11)

struct block_device {
    sector_t bd_start_sect;
    sector_t bd_nr_sectors;
    struct gendisk *bd_disk;
    struct request_queue *bd_queue;
    struct disk_stats *bd_stats;
    unsigned long bd_stamp;
    atomic_t __bd_flags;
    dev_t bd_dev;
    struct address_space *bd_mapping;
    atomic_t bd_openers;
    spinlock_t bd_size_lock;
    void *bd_claiming;
    void *bd_holder;
    const struct blk_holder_ops *bd_holder_ops;
    struct mutex bd_holder_lock;
    int bd_holders;
    struct kobject *bd_holder_dir;
    atomic_t bd_fsfreeze_count;
    struct mutex bd_fsfreeze_mutex;
    struct partition_meta_info *bd_meta_info;
    int bd_writers;
    struct device bd_device;
};

#define bdev_whole(bdev) ((bdev)->bd_disk->part0)
#define dev_to_bdev(dev) container_of(dev, struct block_device, bd_device)
#define bdev_kobj(bdev) (&(bdev)->bd_device.kobj)
#endif
