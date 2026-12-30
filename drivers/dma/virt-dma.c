/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include "virt-dma.h"

static struct virt_dma_desc *to_virt_desc(struct dma_async_tx_descriptor *tx)
{ return container_of(tx, struct virt_dma_desc, tx); }

dma_cookie_t vchan_tx_submit(struct dma_async_tx_descriptor *tx)
{
    struct virt_dma_chan *vc = to_virt_chan(tx->chan);
    unsigned long flags;
    spin_lock_irqsave(&vc->lock, flags);
    dma_cookie_t cookie = dma_cookie_assign(tx);
    list_move_tail(&to_virt_desc(tx)->node, &vc->desc_submitted);
    spin_unlock_irqrestore(&vc->lock, flags);
    return cookie;
}
EXPORT_SYMBOL_GPL(vchan_tx_submit);

int vchan_tx_desc_free(struct dma_async_tx_descriptor *tx)
{
    struct virt_dma_desc *vd = to_virt_desc(tx);
    struct virt_dma_chan *vc = to_virt_chan(tx->chan);
    unsigned long flags;
    spin_lock_irqsave(&vc->lock, flags);
    list_del(&vd->node);
    spin_unlock_irqrestore(&vc->lock, flags);
    vc->desc_free(vd);
    return 0;
}
EXPORT_SYMBOL_GPL(vchan_tx_desc_free);

static void vchan_allocated(struct virt_dma_chan *vc, struct virt_dma_desc *vd)
{
    unsigned long flags;
    spin_lock_irqsave(&vc->lock, flags);
    list_add_tail(&vd->node, &vc->desc_allocated);
    spin_unlock_irqrestore(&vc->lock, flags);
}

struct dma_async_tx_descriptor *vchan_tx_prep(struct virt_dma_chan *vc,
                                               struct virt_dma_desc *vd, unsigned long flags)
{
    struct dma_async_tx_descriptor *tx = &vd->tx;
    dma_async_tx_descriptor_init(tx, &vc->chan);
    tx->tx_submit = vchan_tx_submit;
    tx->desc_free = vchan_tx_desc_free;
    tx->flags = flags;
    vd->tx_result = (struct dmaengine_result){ .result = DMA_TRANS_NOERROR };
    vchan_allocated(vc, vd);
    return tx;
}
EXPORT_SYMBOL_GPL(vchan_tx_prep);

struct virt_dma_desc *vchan_find_desc(struct virt_dma_chan *vc, dma_cookie_t cookie)
{
    struct virt_dma_desc *vd;
    list_for_each_entry(vd, &vc->desc_issued, node)
        if (cookie == vd->tx.cookie) return vd;
    return NULL;
}
EXPORT_SYMBOL_GPL(vchan_find_desc);

void vchan_vdesc_fini(struct virt_dma_desc *vd)
{
    struct virt_dma_chan *vc = to_virt_chan(vd->tx.chan);
    if (dmaengine_desc_test_reuse(&vd->tx)) vchan_allocated(vc, vd);
    else vc->desc_free(vd);
}
EXPORT_SYMBOL_GPL(vchan_vdesc_fini);

/* Invoke callbacks with the channel unlocked. A callback can submit a new
 * transaction or terminate the remaining work on this channel. */
static void vchan_drain(struct list_head *queue, bool notify, bool release)
{
    while (!list_empty(queue)) {
        struct virt_dma_desc *vd = list_first_entry(queue, struct virt_dma_desc, node);
        list_del_init(&vd->node);
        if (notify) dmaengine_desc_get_callback_invoke(&vd->tx, &vd->tx_result);
        if (release) dmaengine_desc_clear_reuse(&vd->tx);
        vchan_vdesc_fini(vd);
    }
}

static void vchan_complete(struct tasklet_struct *task)
{
    struct virt_dma_chan *vc = from_tasklet(vc, task, task);
    struct dmaengine_desc_callback cb = {};
    struct dmaengine_result result = {};
    LIST_HEAD(completed);
    unsigned long flags;
    spin_lock_irqsave(&vc->lock, flags);
    if (vc->cyclic) {
        result = vc->cyclic->tx_result;
        dmaengine_desc_get_callback(&vc->cyclic->tx, &cb);
        vc->cyclic = NULL;
    }
    list_splice_init(&vc->desc_completed, &completed);
    spin_unlock_irqrestore(&vc->lock, flags);
    dmaengine_desc_callback_invoke(&cb, &result);
    vchan_drain(&completed, true, false);
}

void vchan_dma_desc_free_list(struct virt_dma_chan *vc, struct list_head *head)
{
    (void)vc;
    vchan_drain(head, false, false);
}
EXPORT_SYMBOL_GPL(vchan_dma_desc_free_list);

void vchan_synchronize(struct virt_dma_chan *vc)
{
    unsigned long flags;
    LIST_HEAD(list);
    tasklet_kill(&vc->task);
    spin_lock_irqsave(&vc->lock, flags);
    list_splice_init(&vc->desc_terminated, &list);
    spin_unlock_irqrestore(&vc->lock, flags);
    vchan_drain(&list, false, false);
}
EXPORT_SYMBOL_GPL(vchan_synchronize);

void vchan_free_chan_resources(struct virt_dma_chan *vc)
{
    unsigned long flags;
    LIST_HEAD(list);
    spin_lock_irqsave(&vc->lock, flags);
    vc->cyclic = NULL;
    vchan_get_all_descriptors(vc, &list);
    spin_unlock_irqrestore(&vc->lock, flags);
    vchan_drain(&list, false, true);
}
EXPORT_SYMBOL_GPL(vchan_free_chan_resources);

void vchan_init(struct virt_dma_chan *vc, struct dma_device *device)
{
    struct dma_chan *chan = &vc->chan;
    chan->device = device;
    dma_cookie_init(chan);
    spin_lock_init(&vc->lock);
    tasklet_setup(&vc->task, vchan_complete);
    INIT_LIST_HEAD(&vc->desc_allocated);
    INIT_LIST_HEAD(&vc->desc_submitted);
    INIT_LIST_HEAD(&vc->desc_issued);
    INIT_LIST_HEAD(&vc->desc_completed);
    INIT_LIST_HEAD(&vc->desc_terminated);
    list_add_tail(&chan->device_node, &device->channels);
}
EXPORT_SYMBOL_GPL(vchan_init);
