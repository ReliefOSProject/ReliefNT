/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_BLK_TYPES_H
#define RELIEFNT_LINUX_BLK_TYPES_H
#include <linux/types.h>
#include <linux/errno.h>
#include <reliefnt/types.h>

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
struct block_device;
struct gendisk;
struct request_queue;
#endif
