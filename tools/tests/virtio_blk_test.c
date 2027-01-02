/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/blk-mq.h>
#include <linux/idr.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <linux/workqueue.h>

#define DEPTH 8

struct request_data {
    unsigned char bytes[4096];
    blk_status_t status;
    unsigned int completions;
};

static struct virtio_driver *driver;
static struct virtio_device device;
static struct virtio_blk_config config;
static struct virtqueue *vq;
static struct vring ring;
static _Alignas(PAGE_SIZE) unsigned char pages[2 * PAGE_SIZE];
static struct gendisk disk;
static struct block_device partition;
static struct request_queue queue;
static struct blk_mq_hw_ctx context;
static struct blk_mq_tag_set *tags;
static bool id_busy, published, dead, allow_reset;
static unsigned int notifications, resets, capacity_changes;
static uint32_t generation;
static uint8_t status;

struct module __this_module;
struct workqueue_struct *system_wq;
int init_module(void);
void cleanup_module(void);

int __register_virtio_driver(struct virtio_driver *candidate, struct module *owner)
{
    assert(!driver && owner == &__this_module);
    assert(candidate->id_table[0].device == VIRTIO_ID_BLOCK);
    driver = candidate;
    return 0;
}

void unregister_virtio_driver(struct virtio_driver *candidate)
{
    assert(driver == candidate && !device.priv && !id_busy);
    driver = NULL;
}

uint32_t smp_cpu_count(void) { return 1; }
int _printk(const char *format, ...) { (void)format; return 0; }

int ida_alloc_range(struct ida *ida, unsigned int min, unsigned int max, gfp_t flags)
{
    (void)flags;
    assert(ida && !min && max && !id_busy);
    id_busy = true;
    return 0;
}

void ida_free(struct ida *ida, unsigned int id)
{
    assert(ida && !id && id_busy);
    id_busy = false;
}

bool queue_work_on(int cpu, struct workqueue_struct *wq, struct work_struct *work)
{
    (void)cpu;
    assert(wq == system_wq && work->func);
    work->func(work);
    return true;
}

bool cancel_work_sync(struct work_struct *work)
{
    assert(work->func && !work_pending(work));
    return false;
}

int blk_mq_alloc_tag_set(struct blk_mq_tag_set *set)
{
    assert(!tags && set->nr_hw_queues == 1 && set->queue_depth == DEPTH / 2);
    assert(set->ops->queue_rq && set->ops->poll && set->ops->timeout && set->cmd_size);
    tags = set;
    return 0;
}

void blk_mq_free_tag_set(struct blk_mq_tag_set *set)
{
    assert(tags == set && !vq);
    tags = NULL;
}

struct gendisk *__blk_mq_alloc_disk(struct blk_mq_tag_set *set, struct queue_limits *limits,
                                   void *private, struct lock_class_key *key)
{
    assert(set == tags && !key);
    queue = (struct request_queue){ .limits = *limits, .queuedata = private };
    partition = (struct block_device){ .bd_disk = &disk, .bd_queue = &queue };
    disk = (struct gendisk){ .part0 = &partition, .queue = &queue };
    context = (struct blk_mq_hw_ctx){ .queue = &queue };
    return &disk;
}

void set_capacity(struct gendisk *value, sector_t sectors)
{
    assert(value == &disk);
    partition.bd_nr_sectors = sectors;
}

bool set_capacity_and_notify(struct gendisk *value, sector_t sectors)
{
    if (partition.bd_nr_sectors == sectors) return false;
    set_capacity(value, sectors);
    ++capacity_changes;
    return true;
}

void set_disk_ro(struct gendisk *value, bool read_only)
{
    assert(value == &disk);
    if (read_only) set_bit(GD_READ_ONLY, &value->state);
    else clear_bit(GD_READ_ONLY, &value->state);
}

int device_add_disk(struct device *parent, struct gendisk *value, const struct attribute_group **groups)
{
    assert(parent == &device.dev && value == &disk && !groups && !published);
    assert(status & VIRTIO_CONFIG_S_DRIVER_OK);
    assert(!strcmp(disk.disk_name, "vda") && disk.fops->owner == &__this_module);
    published = true;
    return 0;
}

void blk_mark_disk_dead(struct gendisk *value)
{
    assert(value == &disk && !status);
    dead = true;
}

void del_gendisk(struct gendisk *value) { assert(value == &disk && published); published = false; }
void put_disk(struct gendisk *value)
{
    assert(value == &disk && !published);
    value->fops->free_disk(value);
}

void blk_mq_start_request(struct request *request)
{
    assert(request->state == MQ_RQ_IDLE);
    request->state = MQ_RQ_IN_FLIGHT;
}

void blk_mq_end_request(struct request *request, blk_status_t result)
{
    struct request_data *data = request->end_io_data;
    assert(!data->completions);
    request->state = MQ_RQ_COMPLETE;
    data->status = result;
    ++data->completions;
}

void blk_mq_complete_request(struct request *request) { tags->ops->complete(request); }

int __blk_rq_map_sg(struct request_queue *request_queue, struct request *request,
                    struct scatterlist *sg, struct scatterlist **last)
{
    struct request_data *data = request->end_io_data;
    assert(request_queue == &queue && request->nr_phys_segments == 1);
    assert(request->__data_len <= sizeof(data->bytes));
    sg_set_buf(sg, data->bytes, request->__data_len);
    *last = sg;
    return 1;
}

static void read_config(struct virtio_device *dev, unsigned int offset, void *dest, unsigned int len)
{
    assert(dev == &device && offset <= sizeof(config) && len <= sizeof(config) - offset);
    memcpy(dest, (const char *)&config + offset, len);
}

static uint32_t read_generation(struct virtio_device *dev) { assert(dev == &device); return generation; }
static uint8_t read_status(struct virtio_device *dev) { assert(dev == &device); return status; }
static bool kick(struct virtqueue *queue) { assert(queue == vq); ++notifications; return true; }

void virtio_add_status(struct virtio_device *dev, unsigned int bits)
{
    assert(dev == &device);
    status |= bits;
}

void virtio_reset_device(struct virtio_device *dev)
{
    assert(dev == &device);
    if (allow_reset) status = 0;
    ++resets;
}

static int find_queues(struct virtio_device *dev, unsigned int count, struct virtqueue *queues[],
                       struct virtqueue_info info[], struct irq_affinity *affinity)
{
    assert(dev == &device && count == 1 && !vq && affinity);
    memset(pages, 0, sizeof(pages));
    vring_init(&ring, DEPTH, pages, PAGE_SIZE);
    vq = vring_new_virtqueue(0, DEPTH, PAGE_SIZE, dev, true, false, pages, kick,
                            info[0].callback, info[0].name);
    assert(vq);
    queues[0] = vq;
    return 0;
}

static void delete_queues(struct virtio_device *dev)
{
    assert(dev == &device && vq && !status && vq->num_free == DEPTH);
    vring_del_virtqueue(vq);
    vq = NULL;
}

static const struct virtio_config_ops transport = {
    .get = read_config, .generation = read_generation, .get_status = read_status,
    .find_vqs = find_queues, .del_vqs = delete_queues,
};

static void prepare(uint64_t features, unsigned int logical_size)
{
    assert(!vq && !id_busy && !published);
    device = (struct virtio_device){ .features = features, .config = &transport };
    device.dev.driver = &driver->driver;
    INIT_LIST_HEAD(&device.vqs);
    spin_lock_init(&device.vqs_list_lock);
    config = (struct virtio_blk_config){ .capacity = cpu_to_le64(1024), .blk_size = cpu_to_le32(logical_size),
                                        .seg_max = cpu_to_le32(4), .size_max = cpu_to_le32(PAGE_SIZE),
                                        .num_queues = cpu_to_le16(1) };
    generation = capacity_changes = notifications = resets = 0;
    status = VIRTIO_CONFIG_S_FEATURES_OK;
    allow_reset = true;
    dead = false;
}

static struct request *submit(enum req_op op, unsigned int sector, unsigned int length, struct request_data *data)
{
    struct request *request = calloc(1, sizeof(*request) + tags->cmd_size);
    assert(request);
    *request = (struct request){ .q = &queue, .mq_hctx = &context, .cmd_flags = op,
                                 .__sector = sector, .__data_len = length,
                                 .nr_phys_segments = !!length, .end_io_data = data };
    data->completions = 0;
    assert(tags->ops->queue_rq(&context, &(struct blk_mq_queue_data){request, true}) == BLK_STS_OK);
    return request;
}

static void complete_request(unsigned int type, unsigned int sector, unsigned int length,
                             uint8_t result, unsigned int used_length)
{
    unsigned int used = le16_to_cpu(ring.used->idx);
    assert((uint16_t)(le16_to_cpu(ring.avail->idx) - used) == 1);
    unsigned int head = le16_to_cpu(ring.avail->ring[used % DEPTH]);
    const struct vring_desc *desc = &ring.desc[head];
    assert(le32_to_cpu(desc->len) == sizeof(struct virtio_blk_outhdr));
    assert(le16_to_cpu(desc->flags) == VRING_DESC_F_NEXT);
    const struct virtio_blk_outhdr *header = (const void *)(uintptr_t)le64_to_cpu(desc->addr);
    assert(le32_to_cpu(header->type) == type && !header->ioprio && le64_to_cpu(header->sector) == sector);
    desc = &ring.desc[le16_to_cpu(desc->next)];
    if (length) {
        assert(le32_to_cpu(desc->len) == length);
        unsigned char *bytes = (void *)(uintptr_t)le64_to_cpu(desc->addr);
        if (type == VIRTIO_BLK_T_OUT) {
            assert(le16_to_cpu(desc->flags) == VRING_DESC_F_NEXT);
            for (unsigned int i = 0; i < length; ++i) assert(bytes[i] == 0xa7);
        } else {
            assert(le16_to_cpu(desc->flags) == (VRING_DESC_F_NEXT | VRING_DESC_F_WRITE));
            if (result == VIRTIO_BLK_S_OK) memset(bytes, 0x45, length);
        }
        desc = &ring.desc[le16_to_cpu(desc->next)];
    }
    assert(le16_to_cpu(desc->flags) == VRING_DESC_F_WRITE && le32_to_cpu(desc->len) == 1);
    *(uint8_t *)(uintptr_t)le64_to_cpu(desc->addr) = result;
    ring.used->ring[used % DEPTH] = (struct vring_used_elem){cpu_to_le32(head), cpu_to_le32(used_length)};
    ring.used->idx = cpu_to_le16(used + 1);
    assert(vring_interrupt(0, vq) == IRQ_HANDLED);
}

int main(void)
{
    assert(!init_module());
    struct request_data data = {0};

    prepare(BIT_ULL(VIRTIO_BLK_F_RO), 0);
    assert(!driver->probe(&device) && get_disk_ro(&disk));
    assert(queue.limits.logical_block_size == SECTOR_SIZE && !(queue.limits.features & BLK_FEAT_WRITE_CACHE));
    struct request *request = submit(REQ_OP_FLUSH, 0, 0, &data);
    assert(data.completions == 1 && data.status == BLK_STS_OK && !ring.avail->idx);
    free(request);
    driver->remove(&device);

    uint64_t features = BIT_ULL(VIRTIO_BLK_F_BLK_SIZE) | BIT_ULL(VIRTIO_BLK_F_SEG_MAX) |
                        BIT_ULL(VIRTIO_BLK_F_SIZE_MAX) | BIT_ULL(VIRTIO_BLK_F_FLUSH);
    prepare(features, 1000);
    assert(driver->probe(&device) == -EINVAL && !device.priv && !id_busy && !vq);

    prepare(features, 4096);
    assert(!driver->probe(&device) && !get_disk_ro(&disk));
    assert(queue.limits.logical_block_size == 4096 && queue.limits.max_segments == 4);
    assert(queue.limits.features & BLK_FEAT_WRITE_CACHE);
    assert(get_capacity(&disk) == 1024);
    config.capacity = cpu_to_le64(2048);
    driver->config_changed(&device);
    assert(!capacity_changes && get_capacity(&disk) == 1024);
    ++generation;
    driver->config_changed(&device);
    assert(capacity_changes == 1 && get_capacity(&disk) == 2048);

    request = submit(REQ_OP_READ, 24, sizeof(data.bytes), &data);
    complete_request(VIRTIO_BLK_T_IN, 24, sizeof(data.bytes), VIRTIO_BLK_S_OK, sizeof(data.bytes) + 1);
    assert(data.status == BLK_STS_OK && data.completions == 1);
    for (unsigned int i = 0; i < sizeof(data.bytes); ++i) assert(data.bytes[i] == 0x45);
    free(request);

    memset(data.bytes, 0xa7, sizeof(data.bytes));
    request = submit(REQ_OP_WRITE, 32, sizeof(data.bytes), &data);
    complete_request(VIRTIO_BLK_T_OUT, 32, sizeof(data.bytes), VIRTIO_BLK_S_OK, 1);
    assert(data.status == BLK_STS_OK && data.completions == 1);
    free(request);

    request = submit(REQ_OP_FLUSH, 0, 0, &data);
    complete_request(VIRTIO_BLK_T_FLUSH, 0, 0, VIRTIO_BLK_S_UNSUPP, 1);
    assert(data.status == BLK_STS_NOTSUPP && data.completions == 1);
    free(request);

    request = submit(REQ_OP_READ, 40, sizeof(data.bytes), &data);
    complete_request(VIRTIO_BLK_T_IN, 40, sizeof(data.bytes), VIRTIO_BLK_S_OK, 1);
    assert(data.status == BLK_STS_IOERR && data.completions == 1);
    free(request);

    request = submit(REQ_OP_WRITE, 48, sizeof(data.bytes), &data);
    allow_reset = false;
    assert(tags->ops->timeout(request) == BLK_EH_RESET_TIMER);
    assert(resets == 1 && !data.completions && !dead && vq->num_free == DEPTH - 3);
    allow_reset = true;
    assert(tags->ops->timeout(request) == BLK_EH_DONE);
    assert(resets == 2 && data.status == BLK_STS_IOERR && data.completions == 1);
    assert(dead && vq->num_free == DEPTH && notifications == 5);
    free(request);
    driver->remove(&device);
    cleanup_module();
    puts("PASS native virtio-blk: wire requests, geometry changes, short completions and timed-out write ownership");
}
