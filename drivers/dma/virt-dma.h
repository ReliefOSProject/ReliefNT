/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VIRT_DMA_H
#define VIRT_DMA_H
#include <linux/array_size.h>
#include <linux/interrupt.h>
#include "dmaengine.h"

struct virt_dma_desc {
    struct dma_async_tx_descriptor tx;
    struct dmaengine_result tx_result;
    struct list_head node;
};

struct virt_dma_chan {
    struct dma_chan chan;
    struct tasklet_struct task;
    void (*desc_free)(struct virt_dma_desc *);
    spinlock_t lock;
    struct list_head desc_allocated, desc_submitted, desc_issued, desc_completed, desc_terminated;
    struct virt_dma_desc *cyclic;
};

static inline struct virt_dma_chan *to_virt_chan(struct dma_chan *chan)
{ return container_of(chan, struct virt_dma_chan, chan); }

void vchan_init(struct virt_dma_chan *vc, struct dma_device *device);
void vchan_dma_desc_free_list(struct virt_dma_chan *vc, struct list_head *head);
struct virt_dma_desc *vchan_find_desc(struct virt_dma_chan *vc, dma_cookie_t cookie);
struct dma_async_tx_descriptor *vchan_tx_prep(struct virt_dma_chan *vc,
                                               struct virt_dma_desc *vd, unsigned long flags);
dma_cookie_t vchan_tx_submit(struct dma_async_tx_descriptor *tx);
int vchan_tx_desc_free(struct dma_async_tx_descriptor *tx);
void vchan_synchronize(struct virt_dma_chan *vc);
void vchan_free_chan_resources(struct virt_dma_chan *vc);
void vchan_vdesc_fini(struct virt_dma_desc *vd);

/* Drivers hold vc->lock from issue through selection of the active descriptor. */
static inline bool vchan_issue_pending(struct virt_dma_chan *vc)
{
    list_splice_tail_init(&vc->desc_submitted, &vc->desc_issued);
    return !list_empty(&vc->desc_issued);
}
static inline struct virt_dma_desc *vchan_next_desc(struct virt_dma_chan *vc)
{ return list_first_entry_or_null(&vc->desc_issued, struct virt_dma_desc, node); }

static inline void vchan_cookie_complete(struct virt_dma_desc *vd)
{
    struct virt_dma_chan *vc = to_virt_chan(vd->tx.chan);
    dma_cookie_complete(&vd->tx);
    list_add_tail(&vd->node, &vc->desc_completed);
    tasklet_schedule(&vc->task);
}
static inline void vchan_cyclic_callback(struct virt_dma_desc *vd)
{
    struct virt_dma_chan *vc = to_virt_chan(vd->tx.chan);
    vc->cyclic = vd;
    tasklet_schedule(&vc->task);
}
static inline void vchan_terminate_vdesc(struct virt_dma_desc *vd)
{
    struct virt_dma_chan *vc = to_virt_chan(vd->tx.chan);
    if (vd == vc->cyclic) vc->cyclic = NULL;
    list_add_tail(&vd->node, &vc->desc_terminated);
}
static inline void vchan_get_all_descriptors(struct virt_dma_chan *vc, struct list_head *head)
{
    struct list_head *queues[] = {
        &vc->desc_allocated, &vc->desc_submitted, &vc->desc_issued,
        &vc->desc_completed, &vc->desc_terminated,
    };
    for (unsigned int i = 0; i < ARRAY_SIZE(queues); ++i)
        list_splice_tail_init(queues[i], head);
}
#endif
