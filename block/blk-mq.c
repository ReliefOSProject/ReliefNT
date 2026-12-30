/* SPDX-License-Identifier: Apache-2.0 */
#include "blk-mq.h"
#include <asm/processor.h>
#include <linux/irqflags.h>
#include <linux/compiler.h>
#include <linux/completion.h>
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/smp.h>
#include <linux/slab.h>

struct blk_mq_tags {
    unsigned int nr_tags, nr_reserved_tags;
    struct request **rqs, **static_rqs;
    spinlock_t lock;
    struct completion available, reserved_available;
};

void blk_mq_map_queues(struct blk_mq_queue_map *map)
{
    unsigned int cpu;
    if (!map->nr_queues)
        return;
    for_each_possible_cpu(cpu)
        map->mq_map[cpu] = map->queue_offset + cpu % map->nr_queues;
}
EXPORT_SYMBOL_GPL(blk_mq_map_queues);

static void free_tags(struct blk_mq_tag_set *set, struct blk_mq_tags *tags, unsigned int h)
{
    if (!tags)
        return;
    for (unsigned int i = 0; tags->static_rqs && i < tags->nr_tags; ++i) {
        struct request *rq = tags->static_rqs[i];
        if (!rq)
            continue;
        if (set->ops->exit_request)
            set->ops->exit_request(set, rq, h);
        kfree(rq);
    }
    kfree(tags->static_rqs);
    kfree(tags->rqs);
    kfree(tags);
}

void blk_mq_free_tag_set(struct blk_mq_tag_set *set)
{
    if (!set || !set->tags)
        return;
    for (unsigned int i = 0; i < set->nr_hw_queues; ++i)
        free_tags(set, set->tags[i], i);
    kfree(set->tags);
    set->tags = NULL;
    for (unsigned int i = 0; i < set->nr_maps; ++i) {
        kfree(set->map[i].mq_map);
        set->map[i].mq_map = NULL;
    }
}
EXPORT_SYMBOL(blk_mq_free_tag_set);

static int alloc_tags(struct blk_mq_tag_set *set, unsigned int h)
{
    struct blk_mq_tags *tags = kzalloc(sizeof(*tags), GFP_KERNEL);
    if (!tags)
        return -ENOMEM;
    set->tags[h] = tags;
    tags->nr_tags = set->queue_depth;
    tags->nr_reserved_tags = set->reserved_tags;
    spin_lock_init(&tags->lock);
    init_completion(&tags->available);
    init_completion(&tags->reserved_available);
    tags->rqs = kcalloc(tags->nr_tags, sizeof(*tags->rqs), GFP_KERNEL);
    tags->static_rqs = kcalloc(tags->nr_tags, sizeof(*tags->static_rqs), GFP_KERNEL);
    if (!tags->rqs || !tags->static_rqs)
        return -ENOMEM;
    for (unsigned int i = 0; i < tags->nr_tags; ++i) {
        struct request *rq = kzalloc(sizeof(*rq) + set->cmd_size, GFP_KERNEL);
        if (!rq)
            return -ENOMEM;
        rq->tag = rq->internal_tag = -1;
        if (set->ops->init_request) {
            int ret = set->ops->init_request(set, rq, h, set->numa_node);
            if (ret) {
                kfree(rq);
                return ret;
            }
        }
        tags->static_rqs[i] = rq;
    }
    return 0;
}

/** @brief Allocate driver command storage once per tag on each hardware queue.
 * The set can be shared by disks and is freed after the last queue is drained. */
int blk_mq_alloc_tag_set(struct blk_mq_tag_set *set)
{
    if (!set || !set->ops || !set->ops->queue_rq || !set->queue_depth || !set->nr_hw_queues ||
        set->tags || set->nr_maps > HCTX_MAX_TYPES)
        return -EINVAL;
    if (set->queue_depth > BLK_MQ_MAX_DEPTH)
        set->queue_depth = BLK_MQ_MAX_DEPTH;
    if (set->reserved_tags >= set->queue_depth)
        return -EINVAL;
    if (!set->nr_maps)
        set->nr_maps = 1;
    if (set->nr_maps == 1 && set->nr_hw_queues > nr_cpu_ids)
        set->nr_hw_queues = nr_cpu_ids;
    if (set->nr_hw_queues > UINT16_MAX)
        return -EINVAL;
    set->tags = kcalloc(set->nr_hw_queues, sizeof(*set->tags), GFP_KERNEL);
    if (!set->tags)
        return -ENOMEM;
    int ret = -ENOMEM;
    for (unsigned int i = 0; i < set->nr_maps; ++i)
        set->map[i].mq_map = NULL;
    for (unsigned int i = 0; i < set->nr_maps; ++i) {
        set->map[i].mq_map = kcalloc(NR_CPUS, sizeof(unsigned int), GFP_KERNEL);
        if (!set->map[i].mq_map)
            goto fail;
    }
    set->map[HCTX_TYPE_DEFAULT].nr_queues = set->nr_hw_queues;
    if (set->ops->map_queues)
        set->ops->map_queues(set);
    else
        blk_mq_map_queues(&set->map[HCTX_TYPE_DEFAULT]);
    for (unsigned int i = 0; i < set->nr_maps; ++i) {
        struct blk_mq_queue_map *map = &set->map[i];
        if (map->queue_offset > set->nr_hw_queues ||
            map->nr_queues > set->nr_hw_queues - map->queue_offset) {
            ret = -EINVAL;
            goto fail;
        }
    }
    for (unsigned int i = 0; i < set->nr_hw_queues; ++i) {
        ret = alloc_tags(set, i);
        if (ret)
            goto fail;
    }
    return 0;
fail:
    blk_mq_free_tag_set(set);
    return ret;
}
EXPORT_SYMBOL(blk_mq_alloc_tag_set);

void blk_mq_exit_hctxs(struct request_queue *q)
{
    if (!q || !q->tag_set)
        return;
    while (q->nr_hw_queues) {
        unsigned int i = --q->nr_hw_queues;
        struct blk_mq_hw_ctx *hctx = xa_erase(&q->hctx_table, i);
        if (q->mq_ops->exit_hctx)
            q->mq_ops->exit_hctx(hctx, i);
        kfree(hctx);
    }
    xa_destroy(&q->hctx_table);
    q->tag_set = NULL;
    q->mq_ops = NULL;
}

int blk_mq_init_hctxs(struct request_queue *q, struct blk_mq_tag_set *set)
{
    xa_init(&q->hctx_table);
    q->tag_set = set;
    q->mq_ops = set->ops;
    q->nr_requests = set->queue_depth;
    q->rq_timeout = set->timeout ? set->timeout : 30 * HZ;
    int ret = -ENOMEM;
    for (unsigned int h = 0; h < set->nr_hw_queues; ++h) {
        struct blk_mq_hw_ctx *hctx = kzalloc(sizeof(*hctx), GFP_KERNEL);
        if (!hctx) {
            ret = -ENOMEM;
            goto fail;
        }
        hctx->queue = q;
        hctx->queue_num = h;
        hctx->tags = set->tags[h];
        for (unsigned int t = 0; t < set->nr_maps; ++t) {
            struct blk_mq_queue_map *map = &set->map[t];
            if (h >= map->queue_offset && h < map->queue_offset + map->nr_queues)
                hctx->type = t;
        }
        ret = xa_insert(&q->hctx_table, h, hctx, GFP_KERNEL);
        if (!ret && q->mq_ops->init_hctx)
            ret = q->mq_ops->init_hctx(hctx, set->driver_data, h);
        if (ret) {
            xa_erase(&q->hctx_table, h);
            kfree(hctx);
            goto fail;
        }
        ++q->nr_hw_queues;
    }
    return 0;
fail:
    blk_mq_exit_hctxs(q);
    return ret;
}

u32 blk_mq_unique_tag(struct request *rq)
{
    return (rq->mq_hctx->queue_num << BLK_MQ_UNIQUE_TAG_BITS) | (u16)rq->tag;
}
EXPORT_SYMBOL(blk_mq_unique_tag);

static struct request *get_tag(struct blk_mq_hw_ctx *hctx, blk_opf_t opf, blk_mq_req_flags_t flags)
{
    struct blk_mq_tags *tags = hctx->tags;
    bool reserved = flags & BLK_MQ_REQ_RESERVED;
    unsigned int first = reserved ? 0 : tags->nr_reserved_tags;
    unsigned int limit = reserved ? tags->nr_reserved_tags : tags->nr_tags;
    if (first == limit)
        return ERR_PTR(-EINVAL);
    struct completion *available = reserved ? &tags->reserved_available : &tags->available;
    for (;;) {
        unsigned long irqflags;
        spin_lock_irqsave(&tags->lock, irqflags);
        for (unsigned int i = first; i < limit; ++i) {
            if (tags->rqs[i])
                continue;
            struct request *rq = tags->static_rqs[i];
            *rq = (struct request) {
                .q = hctx->queue, .mq_hctx = hctx, .cmd_flags = opf, .tag = i,
                .internal_tag = -1, .state = MQ_RQ_IDLE, .timeout = hctx->queue->rq_timeout,
            };
            refcount_set(&rq->ref, 1);
            tags->rqs[i] = rq;
            spin_unlock_irqrestore(&tags->lock, irqflags);
            return rq;
        }
        if (!(flags & BLK_MQ_REQ_NOWAIT))
            reinit_completion(available);
        spin_unlock_irqrestore(&tags->lock, irqflags);
        if (flags & BLK_MQ_REQ_NOWAIT)
            return ERR_PTR(-EWOULDBLOCK);
        wait_for_completion(available);
    }
}

struct request *blk_mq_alloc_request_hctx(struct request_queue *q, blk_opf_t opf,
                                          blk_mq_req_flags_t flags, unsigned int index)
{
    if (!q || !q->tag_set || index >= q->nr_hw_queues || !(flags & BLK_MQ_REQ_NOWAIT))
        return ERR_PTR(-EINVAL);
    struct blk_mq_hw_ctx *hctx = xa_load(&q->hctx_table, index);
    return hctx ? get_tag(hctx, opf, flags) : ERR_PTR(-EXDEV);
}
EXPORT_SYMBOL_GPL(blk_mq_alloc_request_hctx);

struct request *blk_mq_alloc_request(struct request_queue *q, blk_opf_t opf, blk_mq_req_flags_t flags)
{
    if (!q || !q->tag_set)
        return ERR_PTR(-ENODEV);
    struct blk_mq_tag_set *set = q->tag_set;
    unsigned int type = HCTX_TYPE_DEFAULT;
    if ((opf & REQ_OP_MASK) == REQ_OP_READ && set->map[HCTX_TYPE_READ].nr_queues)
        type = HCTX_TYPE_READ;
    unsigned int cpu = raw_smp_processor_id();
    unsigned int h = set->map[type].mq_map[cpu < NR_CPUS ? cpu : 0];
    struct blk_mq_hw_ctx *hctx = xa_load(&q->hctx_table, h);
    return hctx ? get_tag(hctx, opf, flags) : ERR_PTR(-ENODEV);
}
EXPORT_SYMBOL(blk_mq_alloc_request);

void blk_mq_free_request(struct request *rq)
{
    if (!refcount_dec_and_test(&rq->ref))
        return;
    struct blk_mq_tags *tags = rq->mq_hctx->tags;
    unsigned int tag = rq->tag;
    unsigned long flags;
    spin_lock_irqsave(&tags->lock, flags);
    tags->rqs[tag] = NULL;
    WRITE_ONCE(rq->state, MQ_RQ_IDLE);
    spin_unlock_irqrestore(&tags->lock, flags);
    complete(tag < tags->nr_reserved_tags ? &tags->reserved_available : &tags->available);
}
EXPORT_SYMBOL_GPL(blk_mq_free_request);

void blk_mq_tagset_busy_iter(struct blk_mq_tag_set *set, busy_tag_iter_fn *fn, void *data)
{
    for (unsigned int h = 0; h < set->nr_hw_queues; ++h) {
        struct blk_mq_tags *tags = set->tags[h];
        for (unsigned int i = 0; i < tags->nr_tags; ++i) {
            unsigned long flags;
            spin_lock_irqsave(&tags->lock, flags);
            struct request *rq = tags->rqs[i];
            if (rq && !refcount_inc_not_zero(&rq->ref))
                rq = NULL;
            spin_unlock_irqrestore(&tags->lock, flags);
            if (!rq)
                continue;
            bool more = !blk_mq_request_started(rq) || fn(rq, data);
            blk_mq_free_request(rq);
            if (!more)
                return;
        }
    }
}
EXPORT_SYMBOL(blk_mq_tagset_busy_iter);

void blk_mq_start_request(struct request *rq)
{
    rq->deadline = jiffies + rq->timeout;
    __atomic_store_n(&rq->state, MQ_RQ_IN_FLIGHT, __ATOMIC_RELEASE);
}
EXPORT_SYMBOL(blk_mq_start_request);

void blk_mq_end_request(struct request *rq, blk_status_t status)
{
    struct bio *bio = rq->bio;
    rq->bio = rq->biotail = NULL;
    rq->__data_len = 0;
    __atomic_store_n(&rq->state, MQ_RQ_COMPLETE, __ATOMIC_RELEASE);
    if (!rq->end_io || rq->end_io(rq, status) == RQ_END_IO_FREE)
        blk_mq_free_request(rq);
    while (bio) {
        struct bio *next = bio->bi_next;
        bio->bi_next = NULL;
        bio->bi_status = status;
        bio_endio(bio);
        bio = next;
    }
}
EXPORT_SYMBOL(blk_mq_end_request);

void blk_mq_complete_request(struct request *rq)
{
    enum mq_rq_state active = MQ_RQ_IN_FLIGHT;
    if (!__atomic_compare_exchange_n(&rq->state, &active, MQ_RQ_COMPLETE, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    if (rq->q->mq_ops->complete)
        rq->q->mq_ops->complete(rq);
    else
        blk_mq_end_request(rq, BLK_STS_OK);
}
EXPORT_SYMBOL(blk_mq_complete_request);

int bio_poll(struct bio *bio, struct io_comp_batch *iob, unsigned int flags)
{
    (void)flags;
    blk_qc_t cookie = READ_ONCE(bio->bi_cookie);
    if (cookie == BLK_QC_T_NONE)
        return 0;
    struct request_queue *q = bdev_get_queue(bio->bi_bdev);
    if (!q->mq_ops || !q->mq_ops->poll)
        return 0;
    struct blk_mq_hw_ctx *hctx = xa_load(&q->hctx_table, cookie);
    return hctx ? q->mq_ops->poll(hctx, iob) : 0;
}
EXPORT_SYMBOL_GPL(bio_poll);

static bool check_expired(struct request *rq, void *data)
{
    if (rq->q == data && blk_mq_rq_state(rq) == MQ_RQ_IN_FLIGHT &&
        time_after_eq(jiffies, rq->deadline) && rq->q->mq_ops->timeout &&
        rq->q->mq_ops->timeout(rq) == BLK_EH_RESET_TIMER)
        rq->deadline = jiffies + rq->timeout;
    return true;
}

/* Synchronous callers can reach the block layer before local IRQs are
 * enabled. Keep the caller's mapping pinned until the actual end_io. */
void blk_mq_wait_for_io(struct bio *bio, struct completion *done)
{
    struct request_queue *q = bdev_get_queue(bio->bi_bdev);
    if (!q->mq_ops || !q->mq_ops->poll) {
        wait_for_completion(done);
        return;
    }
    unsigned long expires = jiffies + q->rq_timeout;
    unsigned int spins = 0;
    while (!try_wait_for_completion(done)) {
        bio_poll(bio, NULL, 0);
        if (!(++spins & 255)) {
            if (time_after_eq(jiffies, expires)) {
                blk_mq_tagset_busy_iter(q->tag_set, check_expired, q);
                expires = jiffies + q->rq_timeout;
            }
            if (!irqs_disabled() && wait_for_completion_timeout(done, 1))
                return;
        }
        cpu_relax();
    }
}

void blk_mq_submit_bio(struct bio *bio)
{
    struct request_queue *q = bdev_get_queue(bio->bi_bdev);
    if (!q || !q->mq_ops || !q->mq_ops->queue_rq) {
        bio->bi_status = BLK_STS_NOTSUPP;
        bio_endio(bio);
        return;
    }
    struct request *rq = blk_mq_alloc_request(q, bio->bi_opf, BLK_MQ_REQ_NOWAIT);
    if (IS_ERR(rq)) {
        bio->bi_status = errno_to_blk_status(PTR_ERR(rq));
        bio_endio(bio);
        return;
    }
    rq->__sector = bio->bi_iter.bi_sector;
    rq->__data_len = bio->bi_iter.bi_size;
    rq->bio = rq->biotail = bio;
    int n = blk_rq_count_segments(q, rq);
    if (n < 0) {
        blk_mq_end_request(rq, errno_to_blk_status(n));
        return;
    }
    rq->nr_phys_segments = n;
    bio->bi_cookie = rq->mq_hctx->queue_num;
    const struct blk_mq_queue_data bd = { .rq = rq, .last = true };
    blk_status_t status = q->mq_ops->queue_rq(rq->mq_hctx, &bd);
    /* A successful queue_rq owns the request, even if it completed inline. */
    if (status != BLK_STS_OK) {
        if (status == BLK_STS_RESOURCE || status == BLK_STS_DEV_RESOURCE)
            status = BLK_STS_AGAIN;
        blk_mq_end_request(rq, status);
    }
}
