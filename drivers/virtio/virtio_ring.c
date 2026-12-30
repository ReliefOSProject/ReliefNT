/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <linux/slab.h>

/* Keep the free list and DMA ownership independent of the shared descriptors. */
struct vring_desc_extra {
    dma_addr_t addr;
    u32 len;
    u16 next;
    bool write;
};

struct vring_desc_state_split {
    void *data, *ctx;
    struct vring_desc *indir;
    struct vring_desc_extra *indir_map;
    u32 writable;
    u16 count;
};

struct vring_virtqueue {
    struct virtqueue vq;
    struct device *dma_dev;
    bool (*notify)(struct virtqueue *);
    bool weak_barriers, broken, event, indirect, premapped, own_ring, use_dma_api;
    unsigned int align;
    dma_addr_t queue_dma_addr;
    struct vring vring;
    struct vring_desc_state_split *state;
    struct vring_desc_extra *extra;
    u16 free_head, last_used_idx, avail_idx_shadow, avail_flags_shadow, num_added, pending;
};

#define to_vvq(q) container_of_const(q, struct vring_virtqueue, vq)

struct device *virtqueue_dma_dev(struct virtqueue *vq)
{
    return to_vvq(vq)->dma_dev;
}
EXPORT_SYMBOL_GPL(virtqueue_dma_dev);

size_t virtio_max_dma_size(const struct virtio_device *vdev)
{
    return virtio_has_dma_quirk(vdev) ? SIZE_MAX : dma_get_mask(vdev->dev.parent);
}
EXPORT_SYMBOL_GPL(virtio_max_dma_size);

dma_addr_t virtqueue_dma_map_single_attrs(struct virtqueue *vq, void *ptr, size_t size,
                                          enum dma_data_direction dir, unsigned long attrs)
{
    struct vring_virtqueue *q = to_vvq(vq);
    (void)attrs;
    if (q->use_dma_api)
        return dma_map_single(q->dma_dev, ptr, size, dir);
    return mm_virt_to_phys(ptr);
}
EXPORT_SYMBOL_GPL(virtqueue_dma_map_single_attrs);

void virtqueue_dma_unmap_single_attrs(struct virtqueue *vq, dma_addr_t addr, size_t size,
                                      enum dma_data_direction dir, unsigned long attrs)
{
    struct vring_virtqueue *q = to_vvq(vq);
    (void)attrs;
    if (q->use_dma_api)
        dma_unmap_single(q->dma_dev, addr, size, dir);
}
EXPORT_SYMBOL_GPL(virtqueue_dma_unmap_single_attrs);

int virtqueue_dma_mapping_error(struct virtqueue *vq, dma_addr_t addr)
{
    return to_vvq(vq)->use_dma_api && dma_mapping_error(virtqueue_dma_dev(vq), addr);
}
EXPORT_SYMBOL_GPL(virtqueue_dma_mapping_error);

bool virtqueue_dma_need_sync(struct virtqueue *vq, dma_addr_t addr)
{
    /* The x86 direct DMA domain has no noncoherent or bounce mappings. */
    (void)vq;
    (void)addr;
    return false;
}
EXPORT_SYMBOL_GPL(virtqueue_dma_need_sync);

void virtqueue_dma_sync_single_range_for_cpu(struct virtqueue *vq, dma_addr_t addr,
                                             unsigned long offset, size_t size,
                                             enum dma_data_direction dir)
{
    if (to_vvq(vq)->use_dma_api)
        dma_sync_single_for_cpu(virtqueue_dma_dev(vq), addr + offset, size, dir);
}
EXPORT_SYMBOL_GPL(virtqueue_dma_sync_single_range_for_cpu);

void virtqueue_dma_sync_single_range_for_device(struct virtqueue *vq, dma_addr_t addr,
                                                unsigned long offset, size_t size,
                                                enum dma_data_direction dir)
{
    if (to_vvq(vq)->use_dma_api)
        dma_sync_single_for_device(virtqueue_dma_dev(vq), addr + offset, size, dir);
}
EXPORT_SYMBOL_GPL(virtqueue_dma_sync_single_range_for_device);

int virtqueue_set_dma_premapped(struct virtqueue *vq)
{
    if (vq->num_free != to_vvq(vq)->vring.num)
        return -EINVAL;
    to_vvq(vq)->premapped = true;
    return 0;
}
EXPORT_SYMBOL_GPL(virtqueue_set_dma_premapped);

static void unmap_buffer(struct vring_virtqueue *q, const struct vring_desc_extra *map)
{
    if (q->use_dma_api && !q->premapped)
        dma_unmap_single(q->dma_dev, map->addr, map->len,
                         map->write ? DMA_FROM_DEVICE : DMA_TO_DEVICE);
}

static int map_buffer(struct vring_virtqueue *q, struct vring_desc_extra *map,
                      struct scatterlist *sg, bool write)
{
    map->write = write;
    map->len = q->premapped ? sg_dma_len(sg) : sg->length;
    if (q->premapped) {
        map->addr = sg_dma_address(sg);
    } else if (!q->use_dma_api) {
        map->addr = sg_phys(sg);
    } else {
        map->addr = dma_map_single(q->dma_dev, sg_virt(sg), map->len,
                                   write ? DMA_FROM_DEVICE : DMA_TO_DEVICE);
        if (dma_mapping_error(q->dma_dev, map->addr))
            return -ENOMEM;
    }
    return 0;
}

static void set_desc(struct vring_desc *desc, struct vring_desc_extra *map, u16 flags)
{
    desc->addr = cpu_to_le64(map->addr);
    desc->len = cpu_to_le32(map->len);
    desc->flags = cpu_to_le16(flags);
    desc->next = cpu_to_le16(map->next);
}

/* For add_{out,in}buf, accept a prefix of one SG list. For add_sgs each
 * list is terminated by its own SG_END, including chained allocations. */
static int virtqueue_add(struct virtqueue *vq, struct scatterlist *sgs[],
                         unsigned int out, unsigned int in, unsigned int count,
                         void *data, void *ctx, gfp_t gfp)
{
    struct vring_virtqueue *q = to_vvq(vq);
    if (READ_ONCE(q->broken) || vq->reset)
        return -EIO;
    if (!data || !count || count > q->vring.num || (ctx && q->indirect))
        return -EINVAL;

    u16 head = q->free_head;
    struct vring_desc *indir = NULL;
    if (q->indirect && count > 1 && vq->num_free)
        indir = kmalloc_array(count, sizeof(*indir) + sizeof(*q->extra), gfp);
    unsigned int slots = indir ? 1 : count;
    if (vq->num_free < slots) {
        if (out)
            virtqueue_notify(vq);
        return -ENOSPC;
    }
    struct vring_desc *desc = indir ? indir : q->vring.desc;
    struct vring_desc_extra *map = indir ? (void *)(indir + count) : q->extra;
    u16 first = indir ? 0 : head, id = first;
    u32 writable = 0;
    unsigned int mapped = 0;
    int ret = -EINVAL;
    for (unsigned int i = 0; i < out + in && mapped < count; ++i) {
        bool write = i >= out;
        for (struct scatterlist *sg = sgs[i]; sg && mapped < count; sg = sg_next(sg)) {
            if (indir)
                map[id].next = id + 1;
            ret = map_buffer(q, &map[id], sg, write);
            if (ret)
                goto undo;
            ++mapped;
            if (write && __builtin_add_overflow(writable, map[id].len, &writable)) {
                ret = -EINVAL;
                goto undo;
            }
            u16 flags = write ? VRING_DESC_F_WRITE : 0;
            if (mapped < count)
                flags |= VRING_DESC_F_NEXT;
            set_desc(&desc[id], &map[id], flags);
            id = map[id].next;
        }
    }
    if (mapped != count) {
        ret = -EINVAL;
        goto undo;
    }
    if (indir) {
        struct vring_desc_extra *entry = &q->extra[head];
        entry->len = sizeof(*indir) * count;
        entry->addr = virtqueue_dma_map_single_attrs(vq, indir, entry->len, DMA_TO_DEVICE, 0);
        if (virtqueue_dma_mapping_error(vq, entry->addr)) {
            ret = -ENOMEM;
            goto undo;
        }
        set_desc(&q->vring.desc[head], entry, VRING_DESC_F_INDIRECT);
        id = entry->next;
    }
    q->state[head] = (struct vring_desc_state_split) {
        .data = data, .ctx = ctx, .indir = indir, .indir_map = indir ? map : NULL,
        .writable = writable, .count = count,
    };
    vq->num_free -= slots;
    q->free_head = id;
    ++q->pending;
    q->vring.avail->ring[q->avail_idx_shadow & (q->vring.num - 1)] = cpu_to_le16(head);
    virtio_wmb(q->weak_barriers);
    ++q->avail_idx_shadow;
    WRITE_ONCE(q->vring.avail->idx, cpu_to_le16(q->avail_idx_shadow));
    if (++q->num_added == UINT16_MAX)
        virtqueue_kick(vq);
    return 0;

undo:
    id = first;
    while (mapped--) {
        unmap_buffer(q, &map[id]);
        id = map[id].next;
    }
    kfree(indir);
    return ret;
}

int virtqueue_add_sgs(struct virtqueue *vq, struct scatterlist *sgs[],
                      unsigned int out, unsigned int in, void *data, gfp_t gfp)
{
    unsigned int count = 0;
    if (out > UINT32_MAX - in)
        return -EINVAL;
    for (unsigned int i = 0; i < out + in; ++i)
        for (struct scatterlist *sg = sgs[i]; sg; sg = sg_next(sg))
            if (++count > to_vvq(vq)->vring.num)
                return -EINVAL;
    return virtqueue_add(vq, sgs, out, in, count, data, NULL, gfp);
}
EXPORT_SYMBOL_GPL(virtqueue_add_sgs);

int virtqueue_add_inbuf_ctx(struct virtqueue *vq, struct scatterlist *sg, unsigned int num,
                            void *data, void *ctx, gfp_t gfp)
{
    return virtqueue_add(vq, &sg, 0, 1, num, data, ctx, gfp);
}
EXPORT_SYMBOL_GPL(virtqueue_add_inbuf_ctx);

int virtqueue_add_inbuf(struct virtqueue *vq, struct scatterlist *sg, unsigned int num,
                        void *data, gfp_t gfp)
{
    return virtqueue_add(vq, &sg, 0, 1, num, data, NULL, gfp);
}
EXPORT_SYMBOL_GPL(virtqueue_add_inbuf);

int virtqueue_add_outbuf(struct virtqueue *vq, struct scatterlist *sg, unsigned int num,
                         void *data, gfp_t gfp)
{
    return virtqueue_add(vq, &sg, 1, 0, num, data, NULL, gfp);
}
EXPORT_SYMBOL_GPL(virtqueue_add_outbuf);

bool virtqueue_kick_prepare(struct virtqueue *vq)
{
    struct vring_virtqueue *q = to_vvq(vq);
    virtio_mb(q->weak_barriers);
    u16 end = q->avail_idx_shadow;
    u16 start = end - q->num_added;
    q->num_added = 0;
    if (q->event) {
        u16 event = le16_to_cpu(READ_ONCE(vring_avail_event(&q->vring)));
        return vring_need_event(event, end, start);
    }
    return !(le16_to_cpu(READ_ONCE(q->vring.used->flags)) & VRING_USED_F_NO_NOTIFY);
}
EXPORT_SYMBOL_GPL(virtqueue_kick_prepare);

bool virtqueue_notify(struct virtqueue *vq)
{
    struct vring_virtqueue *q = to_vvq(vq);
    if (READ_ONCE(q->broken))
        return false;
    if (q->notify(vq))
        return true;
    WRITE_ONCE(q->broken, true);
    return false;
}
EXPORT_SYMBOL_GPL(virtqueue_notify);

bool virtqueue_kick(struct virtqueue *vq)
{
    return !virtqueue_kick_prepare(vq) || virtqueue_notify(vq);
}
EXPORT_SYMBOL_GPL(virtqueue_kick);

static void *detach(struct vring_virtqueue *q, u16 head, void **ctx)
{
    struct vring_desc_state_split *s = &q->state[head];
    u16 tail = head;
    if (s->indir) {
        virtqueue_dma_unmap_single_attrs(&q->vq, q->extra[head].addr, q->extra[head].len,
                                         DMA_TO_DEVICE, 0);
        for (unsigned int i = 0; i < s->count; ++i)
            unmap_buffer(q, &s->indir_map[i]);
        kfree(s->indir);
        ++q->vq.num_free;
    } else {
        for (unsigned int i = 0; i < s->count; ++i) {
            if (i)
                tail = q->extra[tail].next;
            unmap_buffer(q, &q->extra[tail]);
        }
        q->vq.num_free += s->count;
    }
    q->extra[tail].next = q->free_head;
    q->free_head = head;
    --q->pending;
    if (ctx)
        *ctx = s->ctx;
    void *data = s->data;
    *s = (struct vring_desc_state_split){0};
    return data;
}

static u16 used_idx(struct vring_virtqueue *q)
{
    return le16_to_cpu(READ_ONCE(q->vring.used->idx));
}

void *virtqueue_get_buf_ctx(struct virtqueue *vq, unsigned int *len, void **ctx)
{
    struct vring_virtqueue *q = to_vvq(vq);
    if (READ_ONCE(q->broken))
        return NULL;
    u16 ready = used_idx(q) - q->last_used_idx;
    if (!ready)
        return NULL;
    virtio_rmb(q->weak_barriers);
    unsigned int slot = q->last_used_idx & (q->vring.num - 1);
    struct vring_used_elem *elem = &q->vring.used->ring[slot];
    u32 id = le32_to_cpu(READ_ONCE(elem->id));
    u32 written = le32_to_cpu(READ_ONCE(elem->len));
    if (ready > q->pending || id >= q->vring.num || !q->state[id].data ||
        written > q->state[id].writable) {
        WRITE_ONCE(q->broken, true);
        return NULL;
    }
    *len = written;
    void *data = detach(q, id, ctx);
    WRITE_ONCE(q->last_used_idx, (u16)(q->last_used_idx + 1));
    if (!(q->avail_flags_shadow & VRING_AVAIL_F_NO_INTERRUPT))
        virtio_store_mb(q->weak_barriers, &vring_used_event(&q->vring),
                        cpu_to_le16(q->last_used_idx));
    return data;
}
EXPORT_SYMBOL_GPL(virtqueue_get_buf_ctx);

void *virtqueue_get_buf(struct virtqueue *vq, unsigned int *len)
{
    return virtqueue_get_buf_ctx(vq, len, NULL);
}
EXPORT_SYMBOL_GPL(virtqueue_get_buf);

void *virtqueue_detach_unused_buf(struct virtqueue *vq)
{
    struct vring_virtqueue *q = to_vvq(vq);
    for (unsigned int i = 0; i < q->vring.num; ++i) {
        if (q->state[i].data) {
            --q->avail_idx_shadow;
            q->vring.avail->idx = cpu_to_le16(q->avail_idx_shadow);
            return detach(q, i, NULL);
        }
    }
    return NULL;
}
EXPORT_SYMBOL_GPL(virtqueue_detach_unused_buf);

void virtqueue_disable_cb(struct virtqueue *vq)
{
    struct vring_virtqueue *q = to_vvq(vq);
    q->avail_flags_shadow |= VRING_AVAIL_F_NO_INTERRUPT;
    if (q->event)
        WRITE_ONCE(vring_used_event(&q->vring), cpu_to_le16(q->last_used_idx - 1));
    else
        WRITE_ONCE(q->vring.avail->flags, cpu_to_le16(q->avail_flags_shadow));
}
EXPORT_SYMBOL_GPL(virtqueue_disable_cb);

static void enable_event(struct vring_virtqueue *q, u16 target)
{
    q->avail_flags_shadow &= ~VRING_AVAIL_F_NO_INTERRUPT;
    if (!q->event)
        WRITE_ONCE(q->vring.avail->flags, cpu_to_le16(q->avail_flags_shadow));
    WRITE_ONCE(vring_used_event(&q->vring), cpu_to_le16(target));
}

unsigned int virtqueue_enable_cb_prepare(struct virtqueue *vq)
{
    struct vring_virtqueue *q = to_vvq(vq);
    enable_event(q, q->last_used_idx);
    return q->last_used_idx;
}
EXPORT_SYMBOL_GPL(virtqueue_enable_cb_prepare);

bool virtqueue_poll(struct virtqueue *vq, unsigned int last_used_idx)
{
    struct vring_virtqueue *q = to_vvq(vq);
    virtio_mb(q->weak_barriers);
    return !READ_ONCE(q->broken) && used_idx(q) != (u16)last_used_idx;
}
EXPORT_SYMBOL_GPL(virtqueue_poll);

bool virtqueue_enable_cb(struct virtqueue *vq)
{
    unsigned int last = virtqueue_enable_cb_prepare(vq);
    return !virtqueue_poll(vq, last);
}
EXPORT_SYMBOL_GPL(virtqueue_enable_cb);

bool virtqueue_enable_cb_delayed(struct virtqueue *vq)
{
    struct vring_virtqueue *q = to_vvq(vq);
    u16 delay = q->pending * 3 / 4;
    enable_event(q, q->last_used_idx + delay);
    virtio_mb(q->weak_barriers);
    return (u16)(used_idx(q) - q->last_used_idx) <= delay;
}
EXPORT_SYMBOL_GPL(virtqueue_enable_cb_delayed);

irqreturn_t vring_interrupt(int irq, void *data)
{
    (void)irq;
    struct virtqueue *vq = data;
    struct vring_virtqueue *q = to_vvq(vq);
    if (READ_ONCE(vq->reset) || used_idx(q) == READ_ONCE(q->last_used_idx))
        return IRQ_NONE;
    if (!READ_ONCE(q->broken) && vq->callback)
        vq->callback(vq);
    return IRQ_HANDLED;
}
EXPORT_SYMBOL_GPL(vring_interrupt);

void vring_transport_features(struct virtio_device *dev)
{
    for (unsigned int bit = VIRTIO_TRANSPORT_F_START; bit < VIRTIO_TRANSPORT_F_END; ++bit) {
        switch (bit) {
        case VIRTIO_RING_F_INDIRECT_DESC:
        case VIRTIO_RING_F_EVENT_IDX:
        case VIRTIO_F_VERSION_1:
        case VIRTIO_F_ACCESS_PLATFORM:
        case VIRTIO_F_ORDER_PLATFORM:
        case VIRTIO_F_NOTIFICATION_DATA:
            break;
        default:
            __virtio_clear_bit(dev, bit);
        }
    }
}
EXPORT_SYMBOL_GPL(vring_transport_features);

u32 vring_notification_data(struct virtqueue *vq)
{
    return vq->index | ((u32)to_vvq(vq)->avail_idx_shadow << 16);
}
EXPORT_SYMBOL_GPL(vring_notification_data);

static void init_split(struct vring_virtqueue *q)
{
    unsigned int n = q->vring.num;
    q->free_head = q->last_used_idx = q->avail_idx_shadow = 0;
    q->num_added = q->pending = q->avail_flags_shadow = 0;
    q->vq.num_free = n;
    q->broken = false;
    for (unsigned int i = 0; i < n; ++i)
        q->extra[i].next = (i + 1) & (n - 1);
    if (!q->vq.callback)
        virtqueue_disable_cb(&q->vq);
}

static int alloc_split(struct vring_virtqueue *q, unsigned int n, void *pages, bool reduce)
{
    if (!n || n > 32768 || (n & (n - 1)) || !q->align || (q->align & (q->align - 1)))
        return -EINVAL;
    dma_addr_t dma = 0;
    if (!pages) {
        for (;;) {
            unsigned int size = vring_size(n, q->align);
            pages = dma_alloc_coherent(q->dma_dev, size, &dma, GFP_KERNEL);
            if (pages)
                break;
            if (!reduce || n == 1 || size <= PAGE_SIZE)
                return -ENOMEM;
            n >>= 1;
        }
    } else {
        dma = mm_virt_to_phys(pages);
    }
    q->state = kcalloc(n, sizeof(*q->state), GFP_KERNEL);
    q->extra = kcalloc(n, sizeof(*q->extra), GFP_KERNEL);
    if (!q->state || !q->extra) {
        kfree(q->state);
        kfree(q->extra);
        if (q->own_ring)
            dma_free_coherent(q->dma_dev, vring_size(n, q->align), pages, dma);
        return -ENOMEM;
    }
    q->queue_dma_addr = dma;
    vring_init(&q->vring, n, pages, q->align);
    init_split(q);
    return 0;
}

static void free_split(struct vring_virtqueue *q)
{
    if (q->own_ring)
        dma_free_coherent(q->dma_dev, vring_size(q->vring.num, q->align),
                          q->vring.desc, q->queue_dma_addr);
    kfree(q->state);
    kfree(q->extra);
}

static struct virtqueue *new_split(unsigned int index, unsigned int num, unsigned int align,
                                   struct virtio_device *dev, bool weak, bool reduce,
                                   bool ctx, void *pages, bool (*notify)(struct virtqueue *),
                                   void (*callback)(struct virtqueue *), const char *name,
                                   struct device *dma_dev)
{
    struct vring_virtqueue *q = kzalloc(sizeof(*q), GFP_KERNEL);
    if (!q)
        return NULL;
    q->vq = (struct virtqueue) {
        .vdev = dev, .index = index, .name = name, .callback = callback, .num_max = num,
    };
    q->dma_dev = dma_dev;
    q->own_ring = !pages;
    q->align = align;
    q->notify = notify;
    q->weak_barriers = weak && !virtio_has_feature(dev, VIRTIO_F_ORDER_PLATFORM);
    q->use_dma_api = !virtio_has_dma_quirk(dev);
    q->event = virtio_has_feature(dev, VIRTIO_RING_F_EVENT_IDX);
    q->indirect = !ctx && virtio_has_feature(dev, VIRTIO_RING_F_INDIRECT_DESC);
    if (alloc_split(q, num, pages, reduce)) {
        kfree(q);
        return NULL;
    }

    unsigned long flags;
    spin_lock_irqsave(&dev->vqs_list_lock, flags);
    list_add_tail(&q->vq.list, &dev->vqs);
    spin_unlock_irqrestore(&dev->vqs_list_lock, flags);
    return &q->vq;
}

struct virtqueue *vring_create_virtqueue_dma(unsigned int index, unsigned int num,
                                             unsigned int align, struct virtio_device *dev,
                                             bool weak, bool reduce, bool ctx,
                                             bool (*notify)(struct virtqueue *),
                                             void (*callback)(struct virtqueue *),
                                             const char *name, struct device *dma_dev)
{
    return new_split(index, num, align, dev, weak, reduce, ctx, NULL,
                     notify, callback, name, dma_dev);
}
EXPORT_SYMBOL_GPL(vring_create_virtqueue_dma);

struct virtqueue *vring_create_virtqueue(unsigned int index, unsigned int num,
                                         unsigned int align, struct virtio_device *dev,
                                         bool weak, bool reduce, bool ctx,
                                         bool (*notify)(struct virtqueue *),
                                         void (*callback)(struct virtqueue *), const char *name)
{
    return vring_create_virtqueue_dma(index, num, align, dev, weak, reduce, ctx,
                                      notify, callback, name, dev->dev.parent);
}
EXPORT_SYMBOL_GPL(vring_create_virtqueue);

struct virtqueue *vring_new_virtqueue(unsigned int index, unsigned int num, unsigned int align,
                                      struct virtio_device *dev, bool weak, bool ctx, void *pages,
                                      bool (*notify)(struct virtqueue *),
                                      void (*callback)(struct virtqueue *), const char *name)
{
    if (!pages)
        return NULL;
    return new_split(index, num, align, dev, weak, false, ctx, pages,
                     notify, callback, name, dev->dev.parent);
}
EXPORT_SYMBOL_GPL(vring_new_virtqueue);

static void recycle_buffers(struct vring_virtqueue *q, void (*recycle)(struct virtqueue *, void *))
{
    for (unsigned int i = 0; i < q->vring.num && q->pending; ++i) {
        if (!q->state[i].data)
            continue;
        void *token = detach(q, i, NULL);
        if (recycle)
            recycle(&q->vq, token);
    }
}

void vring_del_virtqueue(struct virtqueue *vq)
{
    struct vring_virtqueue *q = to_vvq(vq);
    unsigned long flags;
    spin_lock_irqsave(&vq->vdev->vqs_list_lock, flags);
    list_del(&vq->list);
    spin_unlock_irqrestore(&vq->vdev->vqs_list_lock, flags);
    recycle_buffers(q, NULL);
    free_split(q);
    kfree(q);
}
EXPORT_SYMBOL_GPL(vring_del_virtqueue);

static int reset_split(struct virtqueue *vq, unsigned int num,
                       void (*recycle)(struct virtqueue *, void *))
{
    struct vring_virtqueue *q = to_vvq(vq);
    const struct virtio_config_ops *ops = vq->vdev->config;
    if (!q->own_ring || !ops->disable_vq_and_reset || !ops->enable_vq_after_reset)
        return -ENOENT;
    int ret = ops->disable_vq_and_reset(vq);
    if (ret)
        return ret;
    recycle_buffers(q, recycle);
    if (num != q->vring.num) {
        struct vring_virtqueue next = *q;
        ret = alloc_split(&next, num, NULL, false);
        if (!ret) {
            free_split(q);
            *q = next;
        }
    }
    if (ret || num == q->vring.num) {
        __builtin_memset(q->vring.desc, 0, vring_size(q->vring.num, q->align));
        init_split(q);
    }
    return ops->enable_vq_after_reset(vq) ? -EBUSY : ret;
}

int virtqueue_reset(struct virtqueue *vq, void (*recycle)(struct virtqueue *, void *))
{
    return reset_split(vq, to_vvq(vq)->vring.num, recycle);
}
EXPORT_SYMBOL_GPL(virtqueue_reset);

int virtqueue_resize(struct virtqueue *vq, u32 num, void (*recycle)(struct virtqueue *, void *))
{
    if (num > vq->num_max)
        return -E2BIG;
    if (!num || (num & (num - 1)))
        return -EINVAL;
    return num == to_vvq(vq)->vring.num ? 0 : reset_split(vq, num, recycle);
}
EXPORT_SYMBOL_GPL(virtqueue_resize);

unsigned int virtqueue_get_vring_size(const struct virtqueue *vq)
{
    return to_vvq(vq)->vring.num;
}
EXPORT_SYMBOL_GPL(virtqueue_get_vring_size);

const struct vring *virtqueue_get_vring(const struct virtqueue *vq)
{
    return &to_vvq(vq)->vring;
}
EXPORT_SYMBOL_GPL(virtqueue_get_vring);

dma_addr_t virtqueue_get_desc_addr(const struct virtqueue *vq)
{
    return to_vvq(vq)->queue_dma_addr;
}
EXPORT_SYMBOL_GPL(virtqueue_get_desc_addr);

dma_addr_t virtqueue_get_avail_addr(const struct virtqueue *vq)
{
    const struct vring_virtqueue *q = to_vvq(vq);
    return q->queue_dma_addr + ((u8 *)q->vring.avail - (u8 *)q->vring.desc);
}
EXPORT_SYMBOL_GPL(virtqueue_get_avail_addr);

dma_addr_t virtqueue_get_used_addr(const struct virtqueue *vq)
{
    const struct vring_virtqueue *q = to_vvq(vq);
    return q->queue_dma_addr + ((u8 *)q->vring.used - (u8 *)q->vring.desc);
}
EXPORT_SYMBOL_GPL(virtqueue_get_used_addr);

bool virtqueue_is_broken(const struct virtqueue *vq)
{
    return READ_ONCE(to_vvq(vq)->broken);
}
EXPORT_SYMBOL_GPL(virtqueue_is_broken);

void __virtqueue_break(struct virtqueue *vq)
{
    WRITE_ONCE(to_vvq(vq)->broken, true);
}
EXPORT_SYMBOL_GPL(__virtqueue_break);

void __virtqueue_unbreak(struct virtqueue *vq)
{
    WRITE_ONCE(to_vvq(vq)->broken, false);
}
EXPORT_SYMBOL_GPL(__virtqueue_unbreak);

static void set_broken(struct virtio_device *dev, bool broken)
{
    struct virtqueue *vq;
    unsigned long flags;
    spin_lock_irqsave(&dev->vqs_list_lock, flags);
    virtio_device_for_each_vq(dev, vq)
        WRITE_ONCE(to_vvq(vq)->broken, broken);
    spin_unlock_irqrestore(&dev->vqs_list_lock, flags);
}

void virtio_break_device(struct virtio_device *dev)
{
    set_broken(dev, true);
}
EXPORT_SYMBOL_GPL(virtio_break_device);

void __virtio_unbreak_device(struct virtio_device *dev)
{
    set_broken(dev, false);
}
EXPORT_SYMBOL_GPL(__virtio_unbreak_device);
