/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/blk-mq.h>
#include <linux/completion.h>
#include <linux/export.h>
#include <reliefnt/heap.h>

/* One hardware queue. Each tag has persistent driver-private command storage.
 * Keep the reservation bit outside rq so that reinitializing rq is atomic
 * with respect to other tag allocators. */
struct mq_slot {
    bool busy;
    struct request rq;
};

struct blk_mq_tags {
    struct blk_mq_tags *self;
    size_t stride;
    unsigned int count;
    unsigned char slots[] __attribute__((aligned(8)));
};

static struct mq_slot *slot_at(struct blk_mq_tags *tags, unsigned int index)
{
    return (struct mq_slot *)(tags->slots + tags->stride * index);
}

/** @brief Release initialized commands after all attached disks have drained. */
void blk_mq_free_tag_set(struct blk_mq_tag_set *set)
{
    if (!set || !set->tags) return;
    struct blk_mq_tags *tags = set->tags[0];
    while (tags->count) {
        struct request *rq = &slot_at(tags, --tags->count)->rq;
        if (set->ops->exit_request) set->ops->exit_request(set, rq, 0);
    }
    set->tags = NULL;
    kernel_free(tags);
}
EXPORT_SYMBOL(blk_mq_free_tag_set);

/** @brief Preallocate request tags and command space before publishing a disk. */
int blk_mq_alloc_tag_set(struct blk_mq_tag_set *set)
{
    if (!set || !set->ops || !set->ops->queue_rq || !set->queue_depth ||
        !set->nr_hw_queues || set->tags) return -EINVAL;
    if (set->nr_hw_queues != 1 || set->nr_maps > 1 || set->reserved_tags ||
        (set->flags & ~(BLK_MQ_F_SHOULD_MERGE | BLK_MQ_F_BLOCKING | BLK_MQ_F_NO_SCHED |
                        BLK_MQ_F_NO_SCHED_BY_DEFAULT))) return -EOPNOTSUPP;
    if (set->queue_depth > BLK_MQ_MAX_DEPTH) set->queue_depth = BLK_MQ_MAX_DEPTH;
    size_t stride = (sizeof(struct mq_slot) + (size_t)set->cmd_size + 7) & ~(size_t)7;
    if (stride > (SIZE_MAX - sizeof(struct blk_mq_tags)) / set->queue_depth) return -EOVERFLOW;
    size_t size = sizeof(struct blk_mq_tags) + stride * set->queue_depth;
    struct blk_mq_tags *tags = kernel_malloc(size);
    if (!tags) return -ENOMEM;
    __builtin_memset(tags, 0, size);
    tags->self = tags;
    tags->stride = stride;
    set->tags = &tags->self;
    set->nr_maps = 1;
    for (; tags->count < set->queue_depth; ++tags->count) {
        struct request *rq = &slot_at(tags, tags->count)->rq;
        rq->tag = -1;
        if (set->ops->init_request) {
            int rc = set->ops->init_request(set, rq, 0, set->numa_node);
            if (rc) {
                blk_mq_free_tag_set(set);
                return rc;
            }
        }
    }
    return 0;
}
EXPORT_SYMBOL(blk_mq_alloc_tag_set);

/** @brief Publish the in-flight state before the driver exposes a descriptor. */
void blk_mq_start_request(struct request *rq)
{
    enum mq_rq_state idle = MQ_RQ_IDLE;
    __atomic_compare_exchange_n(&rq->state, &idle, MQ_RQ_IN_FLIGHT, false,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}
EXPORT_SYMBOL(blk_mq_start_request);

/** @brief Release the tag before end_io, which may itself issue more I/O. */
void blk_mq_end_request(struct request *rq, blk_status_t error)
{
    if (__atomic_exchange_n(&rq->ended, true, __ATOMIC_ACQ_REL)) return;
    struct bio *bio = rq->bio;
    struct completion *done = rq->waiter;
    __atomic_store_n(&rq->state, MQ_RQ_COMPLETE, __ATOMIC_RELEASE);
    bio->bi_status = error;
    __atomic_store_n(rq->tag_busy, false, __ATOMIC_RELEASE);
    bio_endio(bio);
    complete(done);
}
EXPORT_SYMBOL(blk_mq_end_request);

/** @brief Hand a completed command to the driver's completion routine once. */
void blk_mq_complete_request(struct request *rq)
{
    enum mq_rq_state active = MQ_RQ_IN_FLIGHT;
    if (!__atomic_compare_exchange_n(&rq->state, &active, MQ_RQ_COMPLETE, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    if (rq->q->mq_ops->complete) rq->q->mq_ops->complete(rq);
    else blk_mq_end_request(rq, BLK_STS_OK);
}
EXPORT_SYMBOL(blk_mq_complete_request);

/** @brief Hold each caller-owned buffer until end_request, including IRQ completion.
 * Native queues without a tag set use one stack request and a queue-local tag.
 * A resumable native read owns only the device DMA buffer between attempts.
 */
void blk_mq_submit_bio(struct bio *bio)
{
    struct request_queue *q = bdev_get_queue(bio->bi_bdev);
    if (!q || !q->mq_ops || !q->mq_ops->queue_rq) {
        bio->bi_status = BLK_STS_NOTSUPP;
        bio_endio(bio);
        return;
    }
    struct request local, *rq = NULL;
    bool *busy = &q->tag_busy;
    unsigned int tag = 0;
    if (q->tag_set && q->tag_set->tags) {
        struct blk_mq_tags *tags = q->tag_set->tags[0];
        for (; tag < tags->count; ++tag) {
            struct mq_slot *slot = slot_at(tags, tag);
            if (!__atomic_exchange_n(&slot->busy, true, __ATOMIC_ACQUIRE)) {
                rq = &slot->rq;
                busy = &slot->busy;
                break;
            }
        }
    } else if (!q->tag_set && !__atomic_exchange_n(busy, true, __ATOMIC_ACQUIRE)) {
        rq = &local;
    }
    if (!rq) {
        bio->bi_status = BLK_STS_AGAIN;
        bio_endio(bio);
        return;
    }
    DECLARE_COMPLETION_ONSTACK(done);
    struct blk_mq_hw_ctx hctx = { .queue = q,
        .driver_data = q->tag_set ? q->tag_set->driver_data : q->queuedata };
    *rq = (struct request){
        .q = q, .mq_hctx = &hctx, .cmd_flags = bio->bi_opf, .tag = tag, .tag_busy = busy,
        .__sector = bio->bi_iter.bi_sector, .__data_len = bio->bi_iter.bi_size,
        .bio = bio, .biotail = bio, .state = MQ_RQ_IDLE, .waiter = &done,
    };
    const struct blk_mq_queue_data bd = { .rq = rq, .last = true };
    blk_status_t status = q->mq_ops->queue_rq(&hctx, &bd);
    if (status != BLK_STS_OK) {
        if (status == BLK_STS_RESOURCE || status == BLK_STS_DEV_RESOURCE)
            status = BLK_STS_AGAIN;
        blk_mq_end_request(rq, status);
    }
    wait_for_completion(&done);
}
EXPORT_SYMBOL(blk_mq_submit_bio);
