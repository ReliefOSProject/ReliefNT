/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>

#define DEPTH 8

static bool notify(struct virtqueue *vq)
{
    assert(vq->index == 0);
    return true;
}

static void complete(struct vring *ring, unsigned int id, unsigned int length)
{
    unsigned int used = le16_to_cpu(ring->used->idx);
    ring->used->ring[used % DEPTH] = (struct vring_used_elem){cpu_to_le32(id), cpu_to_le32(length)};
    ring->used->idx = cpu_to_le16(used + 1);
}

static unsigned int last_available(const struct vring *ring)
{
    return le16_to_cpu(ring->avail->ring[(le16_to_cpu(ring->avail->idx) - 1u) % DEPTH]);
}

static void test_split(struct virtio_device *dev, void *pages)
{
    struct vring ring;
    vring_init(&ring, DEPTH, pages, PAGE_SIZE);
    struct virtqueue *vq = vring_new_virtqueue(0, DEPTH, PAGE_SIZE, dev, true, false,
                                               pages, notify, NULL, "test");
    assert(vq && virtqueue_get_vring_size(vq) == DEPTH);

    unsigned char out[32], in[24];
    struct scatterlist out_sg, in_sg;
    sg_init_one(&out_sg, out, sizeof(out));
    sg_init_one(&in_sg, in, sizeof(in));
    struct scatterlist *sgs[] = {&out_sg, &in_sg};
    int cookies[DEPTH];
    unsigned int heads[DEPTH / 2];
    unsigned int bytes = 0;
    for (unsigned int i = 0; i < DEPTH / 2; ++i) {
        assert(!virtqueue_add_sgs(vq, sgs, 1, 1, &cookies[i], GFP_KERNEL));
        heads[i] = last_available(&ring);
        const struct vring_desc *header = &ring.desc[heads[i]];
        const struct vring_desc *data = &ring.desc[le16_to_cpu(header->next)];
        assert(le64_to_cpu(header->addr) == (uintptr_t)out && le16_to_cpu(header->flags) == VRING_DESC_F_NEXT);
        assert(le64_to_cpu(data->addr) == (uintptr_t)in && le16_to_cpu(data->flags) == VRING_DESC_F_WRITE);
    }
    assert(!vq->num_free && virtqueue_add_sgs(vq, sgs, 1, 1, &cookies[4], GFP_KERNEL) == -ENOSPC);
    for (unsigned int i = DEPTH / 2; i-- > 0;) {
        complete(&ring, heads[i], sizeof(in));
        assert(virtqueue_get_buf(vq, &bytes) == &cookies[i] && bytes == sizeof(in));
    }
    assert(vq->num_free == DEPTH);

    for (unsigned int i = 0; i < 131080; ++i) {
        assert(!virtqueue_add_sgs(vq, sgs, 1, 1, &cookies[0], GFP_KERNEL));
        complete(&ring, last_available(&ring), sizeof(in));
        assert(virtqueue_get_buf(vq, &bytes) == &cookies[0] && vq->num_free == DEPTH);
    }
    assert(!virtqueue_add_sgs(vq, sgs, 1, 1, &cookies[0], GFP_KERNEL));
    complete(&ring, DEPTH, sizeof(in));
    assert(!virtqueue_get_buf(vq, &bytes) && virtqueue_is_broken(vq));
    assert(vq->num_free == DEPTH - 2);
    assert(virtqueue_add_sgs(vq, sgs, 1, 1, &cookies[1], GFP_KERNEL) == -EIO);
    /* Only the stopped transport may hand pending token ownership back. */
    assert(virtqueue_detach_unused_buf(vq) == &cookies[0]);
    assert(vq->num_free == DEPTH && !virtqueue_detach_unused_buf(vq));
    vring_del_virtqueue(vq);
}

static void test_indirect(struct virtio_device *dev, void *pages)
{
    __virtio_set_bit(dev, VIRTIO_RING_F_INDIRECT_DESC);
    struct vring ring;
    vring_init(&ring, DEPTH, pages, PAGE_SIZE);
    struct virtqueue *vq = vring_new_virtqueue(0, DEPTH, PAGE_SIZE, dev, true, false,
                                               pages, notify, NULL, "indirect");
    assert(vq);
    unsigned char out[16], in[8];
    struct scatterlist out_sg, in_sg;
    sg_init_one(&out_sg, out, sizeof(out));
    sg_init_one(&in_sg, in, sizeof(in));
    struct scatterlist *sgs[] = {&out_sg, &in_sg};
    int cookie;
    assert(!virtqueue_add_sgs(vq, sgs, 1, 1, &cookie, GFP_KERNEL));
    unsigned int head = last_available(&ring);
    const struct vring_desc *desc = &ring.desc[head];
    assert(vq->num_free == DEPTH - 1 && le16_to_cpu(desc->flags) == VRING_DESC_F_INDIRECT);
    const struct vring_desc *table = (const void *)(uintptr_t)le64_to_cpu(desc->addr);
    assert(le32_to_cpu(desc->len) == 2 * sizeof(*table));
    assert(le64_to_cpu(table[0].addr) == (uintptr_t)out && le32_to_cpu(table[0].len) == sizeof(out));
    assert(le64_to_cpu(table[1].addr) == (uintptr_t)in && le32_to_cpu(table[1].len) == sizeof(in));
    unsigned int bytes = 0;
    complete(&ring, head, sizeof(in) + 1);
    assert(!virtqueue_get_buf(vq, &bytes) && virtqueue_is_broken(vq) && vq->num_free == DEPTH - 1);
    assert(virtqueue_detach_unused_buf(vq) == &cookie && vq->num_free == DEPTH);
    vring_del_virtqueue(vq);
}

int main(void)
{
    struct virtio_device dev = {0};
    INIT_LIST_HEAD(&dev.vqs);
    spin_lock_init(&dev.vqs_list_lock);
    const size_t size = 2 * PAGE_SIZE;
    void *pages = aligned_alloc(PAGE_SIZE, size);
    assert(pages);
    assert(!vring_new_virtqueue(0, 7, PAGE_SIZE, &dev, true, false, pages, NULL, NULL, "bad-depth"));
    assert(!vring_new_virtqueue(0, DEPTH, 7, &dev, true, false, pages, NULL, NULL, "bad-alignment"));
    memset(pages, 0, size);
    test_split(&dev, pages);
    memset(pages, 0, size);
    test_indirect(&dev, pages);
    assert(list_empty(&dev.vqs));
    free(pages);
    puts("PASS native split ring: out-of-order requests, wrap, backpressure and DMA retention");
}
