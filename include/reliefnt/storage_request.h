/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_STORAGE_REQUEST_H
#define RELIEFNT_STORAGE_REQUEST_H
#include <linux/blk-mq.h>
#include <linux/errno.h>

/* The block core splits a bio into bounded contiguous attempts. The disk
 * transports address media in logical blocks and stage data in owned memory
 * or PIO before returning. Never save buffer in a pending command. */
struct storage_extent {
    uint64_t first;
    unsigned int count;
    void *buffer;
};

static inline int storage_request_extent(struct request *rq, struct storage_extent *extent)
{
    unsigned int size = queue_logical_block_size(rq->q);
    unsigned int ratio = size >> SECTOR_SHIFT;
    unsigned int length = blk_rq_bytes(rq);
    struct bio *bio = rq->bio;
    if (req_op(rq) == REQ_OP_FLUSH) return length ? -EINVAL : 0;
    if (req_op(rq) != REQ_OP_READ && req_op(rq) != REQ_OP_WRITE) return -EOPNOTSUPP;
    if (!ratio || (size & (size - 1)) || blk_rq_pos(rq) % ratio || !length || length % size ||
        !bio || bio->bi_next || length != bio->bi_iter.bi_size || !bio_data(bio))
        return -EINVAL;
    const struct bio_vec *v = &bio->bi_io_vec[bio->bi_iter.bi_idx];
    if (length > v->bv_len - bio->bi_iter.bi_bvec_done) return -EINVAL;
    *extent = (struct storage_extent){
        .first = blk_rq_pos(rq) / ratio, .count = length / size, .buffer = bio_data(bio),
    };
    return 0;
}

/* Native continuations need the precise errno after blk_status_t conversion. */
static inline blk_status_t storage_end_request(struct request *rq, int result)
{
    rq->bio->native_errno = result;
    blk_mq_end_request(rq, errno_to_blk_status(result));
    return BLK_STS_OK;
}
#endif
