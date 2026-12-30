/* SPDX-License-Identifier: Apache-2.0 */
#include "blk-mq.h"
#include <linux/export.h>

static int map_segments(struct request_queue *q, struct request *rq,
                        struct scatterlist *sglist, struct scatterlist **last)
{
    struct req_iterator it;
    struct bio_vec vec;
    struct scatterlist *sg = last ? *last : NULL;
    unsigned int max_size = queue_max_segment_size(q);
    unsigned long boundary = queue_segment_boundary(q);
    unsigned int count = 0, length = 0;
    phys_addr_t base = 0;
    void *buffer = NULL;
    rq_for_each_segment(vec, rq, it) {
        u8 *ptr = bvec_virt(&vec);
        unsigned int left = vec.bv_len;
        while (left) {
            phys_addr_t addr = mm_virt_to_phys(ptr);
            if (!addr)
                return -EFAULT;
            unsigned int len = left;
            if (len > max_size)
                len = max_size;
            if (len - 1 > boundary - (addr & boundary))
                len = boundary - (addr & boundary) + 1;
            bool join = count && addr == base + length && ptr == (u8 *)buffer + length &&
                        len <= max_size - length && !((base ^ addr) & ~boundary);
            if (!join) {
                if (++count > queue_max_segments(q))
                    return -E2BIG;
                length = 0;
                base = addr;
                buffer = ptr;
                if (sglist) {
                    if (sg)
                        sg_unmark_end(sg);
                    sg = sg ? sg_next(sg) : sglist;
                    sg_set_buf(sg, ptr, len);
                }
            }
            length += len;
            if (sglist)
                sg->length = length;
            ptr += len;
            left -= len;
        }
    }
    if (last)
        *last = sg;
    if (sg)
        sg_mark_end(sg);
    return count;
}

int blk_rq_count_segments(struct request_queue *q, struct request *rq)
{
    return map_segments(q, rq, NULL, NULL);
}

/** @brief Map a request to a caller-owned scatterlist without mapping DMA.
 * @return Number of entries. The table must cover blk_rq_nr_phys_segments(). */
int __blk_rq_map_sg(struct request_queue *q, struct request *rq, struct scatterlist *sglist,
                    struct scatterlist **last_sg)
{
    return map_segments(q, rq, sglist, last_sg);
}
EXPORT_SYMBOL(__blk_rq_map_sg);
