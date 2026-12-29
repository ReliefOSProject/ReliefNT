/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_BLK_MQ_H
#define RELIEFNT_LINUX_BLK_MQ_H
#include <linux/bio.h>

#define BLK_MQ_MAX_DEPTH 10240
enum {
    BLK_MQ_F_SHOULD_MERGE = 1 << 0,
    BLK_MQ_F_BLOCKING = 1 << 4,
    BLK_MQ_F_NO_SCHED = 1 << 5,
    BLK_MQ_F_NO_SCHED_BY_DEFAULT = 1 << 6,
};
struct blk_mq_tag_set {
    const struct blk_mq_ops *ops;
    unsigned int nr_maps, nr_hw_queues, queue_depth, reserved_tags, cmd_size;
    int numa_node;
    unsigned int timeout, flags;
    void *driver_data;
    struct blk_mq_tags **tags;
};

enum mq_rq_state { MQ_RQ_IDLE, MQ_RQ_IN_FLIGHT, MQ_RQ_COMPLETE };
struct blk_mq_hw_ctx {
    struct request_queue *queue;
    void *driver_data;
    unsigned int queue_num;
};
struct request {
    struct request_queue *q;
    struct blk_mq_hw_ctx *mq_hctx;
    blk_opf_t cmd_flags;
    int tag;
    unsigned int __data_len;
    sector_t __sector;
    struct bio *bio, *biotail;
    enum mq_rq_state state;
    struct completion *waiter;
    bool *tag_busy;
    bool ended;
};
struct blk_mq_queue_data {
    struct request *rq;
    bool last;
};
struct req_iterator {
    struct bvec_iter iter;
    struct bio *bio;
};
#define __rq_for_each_bio(b, rq) for ((b) = (rq)->bio; (b); (b) = (b)->bi_next)
#define rq_for_each_segment(bv, rq, it) \
    __rq_for_each_bio((it).bio, (rq)) bio_for_each_segment(bv, (it).bio, (it).iter)
#define rq_for_each_bvec(bv, rq, it) \
    __rq_for_each_bio((it).bio, (rq)) bio_for_each_bvec(bv, (it).bio, (it).iter)
#define rq_iter_last(bv, it) (!(it).bio->bi_next && (it).iter.bi_size == (bv).bv_len)
struct blk_mq_ops {
    blk_status_t (*queue_rq)(struct blk_mq_hw_ctx *, const struct blk_mq_queue_data *);
    void (*complete)(struct request *);
    int (*init_request)(struct blk_mq_tag_set *, struct request *, unsigned int, unsigned int);
    void (*exit_request)(struct blk_mq_tag_set *, struct request *, unsigned int);
};

int blk_mq_alloc_tag_set(struct blk_mq_tag_set *set);
void blk_mq_free_tag_set(struct blk_mq_tag_set *set);
struct gendisk *__blk_mq_alloc_disk(struct blk_mq_tag_set *set, struct queue_limits *lim,
                                  void *queuedata, struct lock_class_key *key);
#define blk_mq_alloc_disk(set, lim, data) __blk_mq_alloc_disk((set), (lim), (data), NULL)
static inline void *blk_mq_rq_to_pdu(struct request *rq) { return rq + 1; }
static inline struct request *blk_mq_rq_from_pdu(void *pdu) { return (struct request *)pdu - 1; }

static inline enum req_op req_op(const struct request *rq) { return rq->cmd_flags & REQ_OP_MASK; }
static inline sector_t blk_rq_pos(const struct request *rq) { return rq->__sector; }
static inline unsigned int blk_rq_bytes(const struct request *rq) { return rq->__data_len; }
static inline unsigned int blk_rq_sectors(const struct request *rq) { return blk_rq_bytes(rq) >> SECTOR_SHIFT; }
static inline enum mq_rq_state blk_mq_rq_state(struct request *rq)
{
    return __atomic_load_n(&rq->state, __ATOMIC_ACQUIRE);
}
static inline int blk_mq_request_started(struct request *rq) { return blk_mq_rq_state(rq) != MQ_RQ_IDLE; }
static inline int blk_mq_request_completed(struct request *rq) { return blk_mq_rq_state(rq) == MQ_RQ_COMPLETE; }
void blk_mq_start_request(struct request *rq);
void blk_mq_complete_request(struct request *rq);
void blk_mq_end_request(struct request *rq, blk_status_t error);
void blk_mq_submit_bio(struct bio *bio);
#endif
