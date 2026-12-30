/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/blk-mq.h>
#include <linux/idr.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/printk.h>
#include <linux/smp.h>
#include <linux/sprintf.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <linux/workqueue.h>

#define VIRTIO_BLK_INLINE_SG_CNT 2
#define VIRTIO_BLK_MAX_SG_ELEMS 32768

struct virtio_blk_vq {
    struct virtqueue *vq;
    spinlock_t lock;
    char name[16];
};

struct virtio_blk {
    struct virtio_device *vdev;
    struct blk_mq_tag_set tag_set;
    struct gendisk *disk;
    struct virtio_blk_vq *vqs;
    unsigned int num_vqs;
    int index;
    struct work_struct config_work;
    u32 generation;
    bool broken;
};

struct virtblk_req {
    struct virtio_blk_outhdr out_hdr;
    u8 status;
    unsigned int in_hdr_len;
    struct sg_table sg_table;
    struct scatterlist sg[VIRTIO_BLK_INLINE_SG_CNT];
};

static DEFINE_IDA(vd_index_ida);

static void virtblk_name_format(int index, char *name)
{
    char reverse[8];
    unsigned int n = 0;
    do {
        reverse[n++] = 'a' + index % 26;
        index = index / 26 - 1;
    } while (index >= 0);
    *name++ = 'v';
    *name++ = 'd';
    while (n)
        *name++ = reverse[--n];
    *name = '\0';
}

static blk_status_t virtblk_result(struct virtblk_req *cmd)
{
    switch (cmd->status) {
    case VIRTIO_BLK_S_OK: return BLK_STS_OK;
    case VIRTIO_BLK_S_UNSUPP: return BLK_STS_NOTSUPP;
    default: return BLK_STS_IOERR;
    }
}

static void virtblk_unmap_data(struct virtblk_req *cmd)
{
    if (cmd->sg_table.sgl)
        sg_free_table_chained(&cmd->sg_table, VIRTIO_BLK_INLINE_SG_CNT);
}

static void virtblk_request_done(struct request *rq)
{
    struct virtblk_req *cmd = blk_mq_rq_to_pdu(rq);
    blk_status_t status = virtblk_result(cmd);
    virtblk_unmap_data(cmd);
    blk_mq_end_request(rq, status);
}

/* Queue locks protect the ring only. The completion path can submit more
 * requests or retire the disk, so always drop the lock before calling it. */
static int virtblk_drain(struct virtio_blk_vq *q)
{
    unsigned long flags;
    unsigned int len;
    unsigned int completed = 0;
    spin_lock_irqsave(&q->lock, flags);
    do {
        struct virtblk_req *cmd;
        virtqueue_disable_cb(q->vq);
        while ((cmd = virtqueue_get_buf(q->vq, &len))) {
            struct request *rq = blk_mq_rq_from_pdu(cmd);
            if (!len || (cmd->status == VIRTIO_BLK_S_OK && len != cmd->in_hdr_len))
                cmd->status = VIRTIO_BLK_S_IOERR;
            ++completed;
            spin_unlock_irqrestore(&q->lock, flags);
            blk_mq_complete_request(rq);
            spin_lock_irqsave(&q->lock, flags);
        }
    } while (!virtqueue_is_broken(q->vq) && !virtqueue_enable_cb(q->vq));
    spin_unlock_irqrestore(&q->lock, flags);
    return completed;
}

static void virtblk_done(struct virtqueue *vq)
{
    struct virtio_blk *vblk = vq->vdev->priv;
    if (!READ_ONCE(vblk->broken))
        virtblk_drain(&vblk->vqs[vq->index]);
}

static int virtblk_poll(struct blk_mq_hw_ctx *hctx, struct io_comp_batch *iob)
{
    (void)iob;
    struct virtio_blk *vblk = hctx->queue->queuedata;
    if (READ_ONCE(vblk->broken))
        return 0;
    return virtblk_drain(&vblk->vqs[hctx->queue_num]);
}

static blk_status_t virtblk_prep_rq(struct virtio_blk *vblk, struct request *rq)
{
    struct virtblk_req *cmd = blk_mq_rq_to_pdu(rq);
    unsigned int nents = blk_rq_nr_phys_segments(rq);
    u32 type;
    switch (req_op(rq)) {
    case REQ_OP_READ: type = VIRTIO_BLK_T_IN; break;
    case REQ_OP_WRITE: type = VIRTIO_BLK_T_OUT; break;
    case REQ_OP_FLUSH: type = VIRTIO_BLK_T_FLUSH; break;
    default: return BLK_STS_NOTSUPP;
    }
    cmd->out_hdr = (struct virtio_blk_outhdr) {
        .type = cpu_to_virtio32(vblk->vdev, type),
        .sector = cpu_to_virtio64(vblk->vdev, type == VIRTIO_BLK_T_FLUSH ? 0 : blk_rq_pos(rq)),
    };
    cmd->status = 0xff;
    cmd->in_hdr_len = 1 + (req_op(rq) == REQ_OP_READ ? blk_rq_bytes(rq) : 0);
    if (nents) {
        if (sg_alloc_table_chained(&cmd->sg_table, nents, cmd->sg, VIRTIO_BLK_INLINE_SG_CNT))
            return BLK_STS_RESOURCE;
        int count = blk_rq_map_sg(rq->q, rq, cmd->sg_table.sgl);
        if (count <= 0 || (unsigned int)count > nents) {
            virtblk_unmap_data(cmd);
            return BLK_STS_IOERR;
        }
        cmd->sg_table.nents = count;
    }
    return BLK_STS_OK;
}

static int virtblk_add_req(struct virtqueue *vq, struct virtblk_req *cmd, bool write)
{
    struct scatterlist hdr, status, *sgs[3];
    unsigned int out = 0, in = 0;
    sg_init_one(&hdr, &cmd->out_hdr, sizeof(cmd->out_hdr));
    sgs[out++] = &hdr;
    if (cmd->sg_table.nents) {
        if (write)
            sgs[out++] = cmd->sg_table.sgl;
        else
            sgs[out + in++] = cmd->sg_table.sgl;
    }
    sg_init_one(&status, &cmd->status, sizeof(cmd->status));
    sgs[out + in++] = &status;
    return virtqueue_add_sgs(vq, sgs, out, in, cmd, GFP_ATOMIC);
}

static blk_status_t virtio_queue_rq(struct blk_mq_hw_ctx *hctx, const struct blk_mq_queue_data *bd)
{
    struct virtio_blk *vblk = hctx->queue->queuedata;
    struct request *rq = bd->rq;
    if (READ_ONCE(vblk->broken))
        return BLK_STS_OFFLINE;
    if (req_op(rq) == REQ_OP_FLUSH && !virtio_has_feature(vblk->vdev, VIRTIO_BLK_F_FLUSH)) {
        blk_mq_end_request(rq, BLK_STS_OK);
        return BLK_STS_OK;
    }
    blk_status_t status = virtblk_prep_rq(vblk, rq);
    if (status != BLK_STS_OK)
        return status;

    struct virtio_blk_vq *q = &vblk->vqs[hctx->queue_num];
    struct virtblk_req *cmd = blk_mq_rq_to_pdu(rq);
    unsigned long flags;
    spin_lock_irqsave(&q->lock, flags);
    blk_mq_start_request(rq);
    int ret = READ_ONCE(vblk->broken) ? -EIO :
              virtblk_add_req(q->vq, cmd, req_op(rq) == REQ_OP_WRITE);
    bool notify = (!ret && bd->last) && virtqueue_kick_prepare(q->vq);
    if (ret)
        virtqueue_kick(q->vq);
    spin_unlock_irqrestore(&q->lock, flags);
    if (ret) {
        virtblk_unmap_data(cmd);
        return ret == -ENOSPC ? BLK_STS_DEV_RESOURCE :
               ret == -ENOMEM ? BLK_STS_RESOURCE : BLK_STS_IOERR;
    }
    if (notify)
        virtqueue_notify(q->vq);
    return BLK_STS_OK;
}

static void virtio_commit_rqs(struct blk_mq_hw_ctx *hctx)
{
    struct virtio_blk *vblk = hctx->queue->queuedata;
    struct virtio_blk_vq *q = &vblk->vqs[hctx->queue_num];
    unsigned long flags;
    spin_lock_irqsave(&q->lock, flags);
    bool notify = virtqueue_kick_prepare(q->vq);
    spin_unlock_irqrestore(&q->lock, flags);
    if (notify)
        virtqueue_notify(q->vq);
}

/* A timed-out write cannot be replayed. Stop DMA on all queues before
 * completing any token with an error or returning its pages to the caller. */
static enum blk_eh_timer_return virtblk_timeout(struct request *rq)
{
    struct virtio_blk *vblk = rq->q->queuedata;
    WRITE_ONCE(vblk->broken, true);
    virtio_reset_device(vblk->vdev);
    if (vblk->vdev->config->get_status(vblk->vdev))
        return BLK_EH_RESET_TIMER;
    blk_mark_disk_dead(vblk->disk);
    for (unsigned int i = 0; i < vblk->num_vqs; ++i) {
        struct virtio_blk_vq *q = &vblk->vqs[i];
        for (;;) {
            unsigned long flags;
            spin_lock_irqsave(&q->lock, flags);
            struct virtblk_req *cmd = virtqueue_detach_unused_buf(q->vq);
            spin_unlock_irqrestore(&q->lock, flags);
            if (!cmd)
                break;
            cmd->status = VIRTIO_BLK_S_IOERR;
            blk_mq_complete_request(blk_mq_rq_from_pdu(cmd));
        }
    }
    return BLK_EH_DONE;
}

static const struct blk_mq_ops virtio_mq_ops = {
    .queue_rq = virtio_queue_rq,
    .commit_rqs = virtio_commit_rqs,
    .complete = virtblk_request_done,
    .poll = virtblk_poll,
    .timeout = virtblk_timeout,
};

static int init_vq(struct virtio_blk *vblk)
{
    struct virtio_device *vdev = vblk->vdev;
    u16 count = 1;
    virtio_cread_feature(vdev, VIRTIO_BLK_F_MQ, struct virtio_blk_config, num_queues, &count);
    if (!count)
        return -EINVAL;
    if (count > num_possible_cpus())
        count = num_possible_cpus();
    struct virtqueue **vqs = kcalloc(count, sizeof(*vqs), GFP_KERNEL);
    struct virtqueue_info *info = kcalloc(count, sizeof(*info), GFP_KERNEL);
    vblk->vqs = kcalloc(count, sizeof(*vblk->vqs), GFP_KERNEL);
    int ret = -ENOMEM;
    if (!vqs || !info || !vblk->vqs)
        goto out;
    for (unsigned int i = 0; i < count; ++i) {
        struct virtio_blk_vq *q = &vblk->vqs[i];
        spin_lock_init(&q->lock);
        snprintf(q->name, sizeof(q->name), "req.%u", i);
        info[i].name = q->name;
        info[i].callback = virtblk_done;
    }
    struct irq_affinity desc = {0};
    ret = virtio_find_vqs(vdev, count, vqs, info, &desc);
    if (!ret) {
        for (unsigned int i = 0; i < count; ++i)
            vblk->vqs[i].vq = vqs[i];
        vblk->num_vqs = count;
    }
out:
    kfree(vqs);
    kfree(info);
    if (ret) {
        kfree(vblk->vqs);
        vblk->vqs = NULL;
    }
    return ret;
}

static int virtblk_read_limits(struct virtio_blk *vblk, struct queue_limits *lim)
{
    struct virtio_device *dev = vblk->vdev;
    u32 segs = 1, size = 0, logical = SECTOR_SIZE;
    virtio_cread_feature(dev, VIRTIO_BLK_F_SEG_MAX, struct virtio_blk_config, seg_max, &segs);
    virtio_cread_feature(dev, VIRTIO_BLK_F_SIZE_MAX, struct virtio_blk_config, size_max, &size);
    virtio_cread_feature(dev, VIRTIO_BLK_F_BLK_SIZE, struct virtio_blk_config, blk_size, &logical);
    if (logical < SECTOR_SIZE || logical > PAGE_SIZE || (logical & (logical - 1)))
        return -EINVAL;
    if (!segs)
        segs = 1;
    if (segs > VIRTIO_BLK_MAX_SG_ELEMS - 2)
        segs = VIRTIO_BLK_MAX_SG_ELEMS - 2;
    for (unsigned int i = 0; i < vblk->num_vqs; ++i) {
        unsigned int depth = virtqueue_get_vring_size(vblk->vqs[i].vq);
        if (depth < 3)
            return -EINVAL;
        if (segs > depth - 2)
            segs = depth - 2;
    }
    size_t max = virtio_max_dma_size(dev);
    if (!size)
        size = UINT32_MAX;
    if (size > max)
        size = max;
    if (size < logical)
        return -EINVAL;
    lim->max_segments = segs;
    lim->max_segment_size = size;
    /* Leave room for a first partial page when the caller is unaligned. */
    unsigned int extent = size < PAGE_SIZE ? size : PAGE_SIZE;
    lim->max_hw_sectors = segs > 1 ? (segs - 1) * extent / SECTOR_SIZE : logical / SECTOR_SIZE;
    lim->logical_block_size = logical;
    if (virtio_has_feature(dev, VIRTIO_BLK_F_TOPOLOGY)) {
        u8 exp, offset;
        u16 min;
        u32 opt;
        virtio_cread(dev, struct virtio_blk_config, physical_block_exp, &exp);
        virtio_cread(dev, struct virtio_blk_config, alignment_offset, &offset);
        virtio_cread(dev, struct virtio_blk_config, min_io_size, &min);
        virtio_cread(dev, struct virtio_blk_config, opt_io_size, &opt);
        if (exp < 32 && logical <= (UINT32_MAX >> exp))
            lim->physical_block_size = logical << exp;
        lim->alignment_offset = (u32)offset * logical;
        lim->io_min = (u32)min * logical;
        if (opt <= UINT32_MAX / logical)
            lim->io_opt = opt * logical;
    }
    u8 writeback = virtio_has_feature(dev, VIRTIO_BLK_F_FLUSH);
    virtio_cread_feature(dev, VIRTIO_BLK_F_CONFIG_WCE, struct virtio_blk_config, wce, &writeback);
    if (writeback)
        lim->features |= BLK_FEAT_WRITE_CACHE;
    return 0;
}

static void virtblk_config_changed_work(struct work_struct *work)
{
    struct virtio_blk *vblk = container_of(work, struct virtio_blk, config_work);
    if (READ_ONCE(vblk->broken))
        return;
    u64 capacity;
    virtio_cread(vblk->vdev, struct virtio_blk_config, capacity, &capacity);
    set_capacity_and_notify(vblk->disk, capacity);
}

static void virtblk_config_changed(struct virtio_device *vdev)
{
    struct virtio_blk *vblk = vdev->priv;
    if (vdev->config->generation) {
        u32 generation = vdev->config->generation(vdev);
        if (generation == vblk->generation)
            return;
        vblk->generation = generation;
    }
    schedule_work(&vblk->config_work);
}

static void virtblk_free_disk(struct gendisk *disk)
{
    struct virtio_blk *vblk = disk->private_data;
    ida_free(&vd_index_ida, vblk->index);
    kfree(vblk);
}

static const struct block_device_operations virtblk_fops = {
    .owner = THIS_MODULE,
    .free_disk = virtblk_free_disk,
};

static int virtblk_probe(struct virtio_device *dev)
{
    if (!dev->config->get)
        return -EINVAL;
    struct virtio_blk *vblk = kzalloc(sizeof(*vblk), GFP_KERNEL);
    if (!vblk)
        return -ENOMEM;
    int ret = ida_alloc(&vd_index_ida, GFP_KERNEL);
    if (ret < 0) {
        kfree(vblk);
        return ret;
    }
    vblk->index = ret;
    vblk->vdev = dev;
    dev->priv = vblk;
    INIT_WORK(&vblk->config_work, virtblk_config_changed_work);
    ret = init_vq(vblk);
    if (ret)
        goto free;
    struct queue_limits lim = {0};
    ret = virtblk_read_limits(vblk, &lim);
    if (ret)
        goto del_vqs;
    unsigned int depth = vblk->vqs[0].vq->num_free;
    if (!virtio_has_feature(dev, VIRTIO_RING_F_INDIRECT_DESC))
        depth /= 2;
    vblk->tag_set = (struct blk_mq_tag_set) {
        .ops = &virtio_mq_ops, .nr_hw_queues = vblk->num_vqs, .queue_depth = depth,
        .cmd_size = sizeof(struct virtblk_req), .driver_data = vblk, .numa_node = NUMA_NO_NODE,
        .flags = BLK_MQ_F_SHOULD_MERGE, .timeout = 30 * HZ,
    };
    ret = blk_mq_alloc_tag_set(&vblk->tag_set);
    if (ret)
        goto del_vqs;
    struct gendisk *disk = blk_mq_alloc_disk(&vblk->tag_set, &lim, vblk);
    if (IS_ERR(disk)) {
        ret = PTR_ERR(disk);
        goto free_tags;
    }
    vblk->disk = disk;
    disk->fops = &virtblk_fops;
    disk->private_data = vblk;
    virtblk_name_format(vblk->index, disk->disk_name);
    set_disk_ro(disk, virtio_has_feature(dev, VIRTIO_BLK_F_RO));
    if (dev->config->generation)
        vblk->generation = dev->config->generation(dev);
    u64 sectors;
    virtio_cread(dev, struct virtio_blk_config, capacity, &sectors);
    set_capacity(disk, sectors);
    virtio_device_ready(dev);
    ret = device_add_disk(&dev->dev, disk, NULL);
    if (!ret) {
        pr_info("virtio_blk %s: [%s] %llu sectors, %u logical bytes, %u queues\n",
                dev_name(&dev->dev), disk->disk_name, (unsigned long long)sectors,
                lim.logical_block_size, vblk->num_vqs);
        return 0;
    }
    /* Probe still owns the controller until queue teardown is finished. */
    disk->fops = NULL;
    put_disk(disk);
free_tags:
    blk_mq_free_tag_set(&vblk->tag_set);
del_vqs:
    virtio_reset_device(dev);
    dev->config->del_vqs(dev);
    kfree(vblk->vqs);
free:
    dev->priv = NULL;
    ida_free(&vd_index_ida, vblk->index);
    kfree(vblk);
    return ret;
}

static void virtblk_remove(struct virtio_device *dev)
{
    struct virtio_blk *vblk = dev->priv;
    cancel_work_sync(&vblk->config_work);
    del_gendisk(vblk->disk);
    WRITE_ONCE(vblk->broken, true);
    virtio_reset_device(dev);
    dev->config->del_vqs(dev);
    blk_mq_free_tag_set(&vblk->tag_set);
    kfree(vblk->vqs);
    dev->priv = NULL;
    put_disk(vblk->disk);
}

static const struct virtio_device_id id_table[] = {
    { VIRTIO_ID_BLOCK, VIRTIO_DEV_ANY_ID }, { }
};
MODULE_DEVICE_TABLE(virtio, id_table);

static const unsigned int features[] = {
    VIRTIO_BLK_F_SIZE_MAX, VIRTIO_BLK_F_SEG_MAX, VIRTIO_BLK_F_RO,
    VIRTIO_BLK_F_BLK_SIZE, VIRTIO_BLK_F_FLUSH, VIRTIO_BLK_F_TOPOLOGY,
    VIRTIO_BLK_F_CONFIG_WCE, VIRTIO_BLK_F_MQ,
};
static struct virtio_driver virtio_blk = {
    .driver.name = "virtio_blk", .id_table = id_table,
    .feature_table = features, .feature_table_size = sizeof(features) / sizeof(features[0]),
    .probe = virtblk_probe, .remove = virtblk_remove,
    .config_changed = virtblk_config_changed,
};
module_virtio_driver(virtio_blk);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("VirtIO block driver");
