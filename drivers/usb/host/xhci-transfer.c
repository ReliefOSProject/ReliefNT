/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"
#include <linux/slab.h>

struct urb_priv {
    struct list_head td_list, done;
    struct urb *urb;
    struct xhci_completion completion;
    unsigned int num_trbs;
    void *ctrl_buf;
    dma_addr_t ctrl_dma;
    unsigned int ctrl_offset;
    struct xhci_trb trbs[XHCI_TD_MAX_TRBS];
};

static void xhci_urb_free_priv(struct urb_priv *priv)
{
    if (priv->ctrl_buf) {
        struct urb *urb = priv->urb;
        usb_free_coherent(urb->dev, 2u * urb->transfer_buffer_length,
                          priv->ctrl_buf, priv->ctrl_dma);
    }
    kfree(priv);
}

static int xhci_queue_ctrl_tx(struct urb_priv *priv, gfp_t flags)
{
    struct urb *urb = priv->urb;
    const struct usb_ctrlrequest *req = (const void *)urb->setup_packet;
    if (req->bRequestType == USB_RECIP_DEVICE && req->bRequest == USB_REQ_SET_ADDRESS)
        return -EPIPE;
    if (urb->num_sgs) return -EINVAL;
    unsigned int length = urb->transfer_buffer_length;
    dma_addr_t dma = urb->transfer_dma;
    if (length && xhci_boundary_chunk(dma, length) != length) {
        if (!urb->transfer_buffer) return -EINVAL;
        /* Keep the control data stage in a single TRB. One of the two
         * subranges of this allocation fits in a single 64 KiB window. */
        priv->ctrl_buf = usb_alloc_coherent(urb->dev, 2u * length, flags, &priv->ctrl_dma);
        if (!priv->ctrl_buf) return -ENOMEM;
        unsigned int available = xhci_boundary_chunk(priv->ctrl_dma, length);
        priv->ctrl_offset = available < length ? available : 0;
        dma = priv->ctrl_dma + priv->ctrl_offset;
        if (usb_urb_dir_out(urb))
            memcpy((u8 *)priv->ctrl_buf + priv->ctrl_offset, urb->transfer_buffer, length);
    }
    return xhci_build_control(urb->setup_packet, dma, length, priv->trbs, &priv->num_trbs);
}

static int queue_range(struct urb_priv *priv, dma_addr_t dma, unsigned int bytes,
                       unsigned int remaining)
{
    struct urb *urb = priv->urb;
    unsigned int maxp = usb_endpoint_maxp(&urb->ep->desc);
    do {
        if (priv->num_trbs >= XHCI_TD_MAX_TRBS) return -EMSGSIZE;
        struct xhci_trb *trb = &priv->trbs[priv->num_trbs++];
        unsigned int size = xhci_boundary_chunk(dma, bytes);
        if (!size && bytes) return -EINVAL;
        int rc = xhci_build_normal(dma, size, usb_urb_dir_in(urb), trb);
        if (rc) return rc;
        remaining -= size;
        if (remaining) {
            unsigned int packets = (urb->transfer_buffer_length + maxp - 1) / maxp;
            packets -= (urb->transfer_buffer_length - remaining) / maxp;
            trb->status |= (packets > 31 ? 31 : packets) << 17;
            trb->control = (trb->control & ~BIT(5)) | XHCI_TRB_CHAIN;
        }
        dma += size;
        bytes -= size;
    } while (bytes);
    return 0;
}

static int xhci_queue_bulk_tx(struct urb_priv *priv)
{
    struct urb *urb = priv->urb;
    unsigned int left = urb->transfer_buffer_length;
    int rc = 0;
    if (urb->num_sgs) {
        struct scatterlist *sg = urb->sg;
        for (int i = 0; i < urb->num_mapped_sgs && sg && left; ++i, sg = sg_next(sg)) {
            unsigned int size = sg_dma_len(sg);
            if (!size) continue;
            if (size > left) size = left;
            rc = queue_range(priv, sg_dma_address(sg), size, left);
            if (rc) return rc;
            left -= size;
        }
        if (left || !priv->num_trbs) return -EINVAL;
    } else rc = queue_range(priv, urb->transfer_dma, left, left);
    if (rc) return rc;
    if (usb_pipebulk(urb->pipe) && usb_urb_dir_out(urb) &&
        (urb->transfer_flags & URB_ZERO_PACKET) && urb->transfer_buffer_length &&
        !(urb->transfer_buffer_length % usb_endpoint_maxp(&urb->ep->desc))) {
        priv->trbs[priv->num_trbs - 1].control &= ~BIT(5);
        return queue_range(priv, 0, 0, 0);
    }
    return 0;
}

static int xhci_start_next(struct xhci_hcd *xhci, struct xhci_virt_ep *ep)
{
    if (list_empty(&ep->td_list) || ep->ep_state || ep->ring->used) return 0;
    if (__atomic_load_n(&xhci->stop.failed, __ATOMIC_ACQUIRE)) return -ESHUTDOWN;
    struct urb_priv *priv = list_first_entry(&ep->td_list, struct urb_priv, td_list);
    int rc = xhci_ring_submit(ep->ring, priv->trbs, priv->num_trbs, &priv->completion.pending);
    if (rc) return rc;
    dma_wmb();
    xhci_write(xhci, xhci->doorbells + ep->vdev->slot_id * 4u, ep->ep_index + 1);
    return 0;
}

/** @brief Publish a prepared request to one endpoint. Independent rings
 * can make progress without sharing a host-wide transfer buffer or lock
 * across USB transactions.
 */
int xhci_urb_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t flags)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    if (usb_pipeisoc(urb->pipe) || urb->stream_id) return -EOPNOTSUPP;
    unsigned int index = xhci_get_endpoint_index(&urb->ep->desc);
    if (index >= 31) return -EINVAL;
    struct urb_priv *priv = kzalloc(sizeof(*priv), flags);
    if (!priv) return -ENOMEM;
    priv->urb = urb;
    INIT_LIST_HEAD(&priv->done);
    priv->completion = (struct xhci_completion){
        .pending = { .length = urb->transfer_buffer_length, .event_type = XHCI_EVENT_TRANSFER,
                     .slot = urb->dev->slot_id, .endpoint = index + 1 },
        .input = usb_urb_dir_in(urb), .control = usb_pipecontrol(urb->pipe),
    };
    int rc = usb_pipecontrol(urb->pipe) ? xhci_queue_ctrl_tx(priv, flags) : xhci_queue_bulk_tx(priv);
    if (rc) goto fail;
    unsigned long irqflags;
    spin_lock_irqsave(&xhci->lock, irqflags);
    struct xhci_virt_device *vdev = xhci->devs[urb->dev->slot_id];
    if (!vdev || vdev->udev != urb->dev) { rc = -ENODEV; goto out; }
    struct xhci_virt_ep *ep = &vdev->eps[index];
    if (!ep->ring || ep->ep != urb->ep) { rc = -ENOENT; goto out; }
    rc = usb_hcd_link_urb_to_ep(hcd, urb);
    if (rc) goto out;
    urb->hcpriv = priv;
    list_add_tail(&priv->td_list, &ep->td_list);
    rc = xhci_start_next(xhci, ep);
    if (rc) {
        list_del_init(&priv->td_list);
        usb_hcd_unlink_urb_from_ep(hcd, urb);
        urb->hcpriv = NULL;
    }
out:
    spin_unlock_irqrestore(&xhci->lock, irqflags);
fail:
    if (rc) xhci_urb_free_priv(priv);
    return rc;
}

void xhci_handle_transfer(struct xhci_hcd *xhci, const struct xhci_trb *event)
{
    unsigned int slot = event->control >> 24;
    unsigned int dci = (event->control >> 16) & 31;
    struct xhci_virt_device *vdev = xhci->devs[slot];
    if (!vdev || !dci || !vdev->udev) return;
    struct xhci_virt_ep *ep = &vdev->eps[dci - 1];
    if (list_empty(&ep->td_list) || (ep->ep_state & SET_DEQ_PENDING)) return;
    struct urb_priv *priv = list_first_entry(&ep->td_list, struct urb_priv, td_list);
    if (!xhci_complete_event(&priv->completion, event) || !priv->completion.done) return;
    list_add_tail(&priv->done, &xhci->giveback);
}

/* Do not touch a TD's DMA mapping until the HC has stopped fetching the
 * ring and advanced to the first TRB following the abandoned transaction. */
static int xhci_stop_endpoint(struct xhci_hcd *xhci, struct xhci_virt_ep *ep, bool halted)
{
    u32 target = ((u32)ep->vdev->slot_id << 24) | ((ep->ep_index + 1) << 16);
    struct xhci_trb cmd = { .control = target | XHCI_TRB_TYPE(halted ? 14 : 15) };
    int rc = xhci_command(xhci, cmd, NULL);
    if (rc == -EINVAL) {
        /* A stall and a Stop Endpoint command can race. Re-read the state
         * written by hardware before retrying with a Reset Endpoint. */
        dma_rmb();
        u32 *out = ep->vdev->out_ctx.cpu;
        u32 state = out[(ep->ep_index + 1) * (xhci->stride / 4)] & 7;
        if (state == 3) rc = 0;
        else if (!halted && state == 2) {
            cmd.control = target | XHCI_TRB_TYPE(14);
            rc = xhci_command(xhci, cmd, NULL);
        }
    }
    if (rc) return rc;
    u64 addr = (ep->ring->dma + 16u * ep->ring->producer) | ep->ring->cycle;
    cmd = (struct xhci_trb) {
        .lo = (u32)addr, .hi = addr >> 32, .control = target | XHCI_TRB_TYPE(16),
    };
    return xhci_command(xhci, cmd, NULL);
}

/* Enter holding the HC lock. SET_DEQ_PENDING transfers retirement ownership
 * across the command wait. An unlink arriving during that wait only changes
 * urb->unlinked, which the core examines before invoking the callback. */
static void xhci_finish_urb(struct xhci_hcd *xhci, struct urb_priv *priv,
                            unsigned long flags, int status)
{
    struct urb *urb = priv->urb;
    struct usb_hcd *hcd = bus_to_hcd(urb->dev->bus);
    struct xhci_virt_ep *ep = urb->ep->hcpriv;
    struct xhci_completion *c = &priv->completion;
    bool active = c->pending.count != 0;
    bool recover = active && (!c->done || c->recovery);
    list_del_init(&priv->done);
    if (recover) {
        ep->ep_state |= SET_DEQ_PENDING;
        xhci_ring_quarantine(ep->ring);
        spin_unlock_irqrestore(&xhci->lock, flags);
        int rc = xhci_stop_endpoint(xhci, ep, c->recovery);
        if (rc) {
            if (xhci_halt(xhci)) xhci->pdev->error_state = pci_channel_io_perm_failure;
            status = -ESHUTDOWN;
        }
        spin_lock_irqsave(&xhci->lock, flags);
        ep->ep_state &= ~SET_DEQ_PENDING;
    }
    if (active) xhci_ring_reclaim(ep->ring, c->pending.count, recover);
    list_del_init(&priv->td_list);
    usb_hcd_unlink_urb_from_ep(hcd, urb);
    if (active && !list_empty(&ep->td_list)) {
        int rc = xhci_start_next(xhci, ep);
        if (rc) {
            struct urb_priv *next = list_first_entry(&ep->td_list, struct urb_priv, td_list);
            next->completion.result = rc;
            next->completion.done = true;
            list_add_tail(&next->done, &xhci->giveback);
        }
    }
    spin_unlock_irqrestore(&xhci->lock, flags);
    urb->actual_length = c->actual;
    if (priv->ctrl_buf && c->input && c->actual)
        memcpy(urb->transfer_buffer, (u8 *)priv->ctrl_buf + priv->ctrl_offset, c->actual);
    xhci_urb_free_priv(priv);
    usb_hcd_giveback_urb(hcd, urb, status);
}

void xhci_giveback_urbs(struct xhci_hcd *xhci)
{
    for (;;) {
        unsigned long flags;
        spin_lock_irqsave(&xhci->lock, flags);
        struct urb_priv *priv = list_first_entry_or_null(&xhci->giveback, struct urb_priv, done);
        if (!priv) {
            spin_unlock_irqrestore(&xhci->lock, flags);
            break;
        }
        xhci_finish_urb(xhci, priv, flags, priv->completion.result);
    }
}

int xhci_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    unsigned long flags;
    spin_lock_irqsave(&xhci->lock, flags);
    int rc = usb_hcd_check_unlink_urb(hcd, urb, status);
    if (!rc) {
        struct urb_priv *priv = urb->hcpriv;
        struct xhci_virt_ep *ep = urb->ep->hcpriv;
        if (!priv->completion.pending.count || !(ep->ep_state & SET_DEQ_PENDING)) {
            xhci_finish_urb(xhci, priv, flags, status);
            return 0;
        }
    }
    spin_unlock_irqrestore(&xhci->lock, flags);
    return rc;
}
