/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_BLK_MQ_H
#define RELIEFNT_LINUX_BLK_MQ_H
#include <linux/bio.h>
#include <linux/scatterlist.h>

struct request;
struct io_comp_batch;
enum rq_end_io_ret { RQ_END_IO_NONE, RQ_END_IO_FREE };
typedef enum rq_end_io_ret rq_end_io_fn(struct request *, blk_status_t);
typedef bool busy_tag_iter_fn(struct request *, void *);
typedef unsigned int blk_mq_req_flags_t;
typedef unsigned int req_flags_t;
enum blk_eh_timer_return { BLK_EH_DONE, BLK_EH_RESET_TIMER };
enum hctx_type { HCTX_TYPE_DEFAULT, HCTX_TYPE_READ, HCTX_TYPE_POLL, HCTX_MAX_TYPES };
struct blk_mq_queue_map {
    unsigned int *mq_map;
    unsigned int nr_queues, queue_offset;
};
enum {
    BLK_MQ_REQ_NOWAIT = 1U << 0,
    BLK_MQ_REQ_RESERVED = 1U << 1,
    BLK_MQ_REQ_PM = 1U << 2,
    BLK_MQ_UNIQUE_TAG_BITS = 16,
    BLK_MQ_UNIQUE_TAG_MASK = 0xffff,
};
#define BLK_MQ_NO_HCTX_IDX ((unsigned int)-1)
#define BLKDEV_DEFAULT_RQ 128

#define BLK_MQ_MAX_DEPTH 10240
enum {
    BLK_MQ_F_SHOULD_MERGE = 1 << 0,
    BLK_MQ_F_TAG_QUEUE_SHARED = 1 << 1,
    BLK_MQ_F_STACKING = 1 << 2,
    BLK_MQ_F_TAG_HCTX_SHARED = 1 << 3,
    BLK_MQ_F_BLOCKING = 1 << 4,
    BLK_MQ_F_NO_SCHED = 1 << 5,
    BLK_MQ_F_NO_SCHED_BY_DEFAULT = 1 << 6,
};
struct blk_mq_tag_set {
    struct blk_mq_queue_map map[HCTX_MAX_TYPES];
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
    struct blk_mq_tags *tags;
    unsigned short type;
};
struct request {
    struct request_queue *q;
    struct blk_mq_hw_ctx *mq_hctx;
    blk_opf_t cmd_flags;
    req_flags_t rq_flags;
    int tag, internal_tag;
    unsigned int timeout;
    unsigned long deadline;
    unsigned short nr_phys_segments;
    unsigned int __data_len;
    sector_t __sector;
    struct bio *bio, *biotail;
    enum mq_rq_state state;
    refcount_t ref;
    rq_end_io_fn *end_io;
    void *end_io_data;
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
    void (*commit_rqs)(struct blk_mq_hw_ctx *);
    enum blk_eh_timer_return (*timeout)(struct request *);
    int (*poll)(struct blk_mq_hw_ctx *, struct io_comp_batch *);
    void (*complete)(struct request *);
    int (*init_hctx)(struct blk_mq_hw_ctx *, void *, unsigned int);
    void (*exit_hctx)(struct blk_mq_hw_ctx *, unsigned int);
    void (*map_queues)(struct blk_mq_tag_set *);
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
void blk_mq_map_queues(struct blk_mq_queue_map *map);
void blk_mq_tagset_busy_iter(struct blk_mq_tag_set *set, busy_tag_iter_fn *fn, void *data);
struct request *blk_mq_alloc_request(struct request_queue *q, blk_opf_t opf, blk_mq_req_flags_t flags);
struct request *blk_mq_alloc_request_hctx(struct request_queue *q, blk_opf_t opf,
                                          blk_mq_req_flags_t flags, unsigned int index);
void blk_mq_free_request(struct request *rq);
u32 blk_mq_unique_tag(struct request *rq);
static inline u16 blk_mq_unique_tag_to_hwq(u32 tag) { return tag >> BLK_MQ_UNIQUE_TAG_BITS; }
static inline u16 blk_mq_unique_tag_to_tag(u32 tag) { return tag & BLK_MQ_UNIQUE_TAG_MASK; }
static inline unsigned short blk_rq_nr_phys_segments(const struct request *rq)
{
    return rq->nr_phys_segments;
}
int __blk_rq_map_sg(struct request_queue *q, struct request *rq, struct scatterlist *sglist,
                    struct scatterlist **last_sg);
static inline int blk_rq_map_sg(struct request_queue *q, struct request *rq, struct scatterlist *sg)
{
    struct scatterlist *last = NULL;
    return __blk_rq_map_sg(q, rq, sg, &last);
}
#define queue_for_each_hw_ctx(q, hctx, i) xa_for_each(&(q)->hctx_table, i, hctx)
#endif
