/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"
#include <linux/slab.h>

static struct xhci_ring *xhci_ring_alloc(struct xhci_hcd *xhci)
{
    struct xhci_ring *ring = kzalloc(sizeof(*ring), GFP_KERNEL);
    if (!ring) return NULL;
    struct xhci_dma buffer = {0};
    if (xhci_dma_alloc(xhci, &buffer, 1) ||
        xhci_ring_init(ring, buffer.cpu, buffer.physical, XHCI_RING_COUNT)) {
        xhci_dma_release(&buffer);
        kfree(ring);
        return NULL;
    }
    return ring;
}

static void xhci_ring_free(struct xhci_hcd *xhci, struct xhci_ring *ring)
{
    if (!ring) return;
    struct xhci_dma buffer = {
        .dev = &xhci->pdev->dev, .physical = ring->dma, .pages = 1, .cpu = (void *)ring->trbs,
    };
    xhci_dma_release(&buffer);
    kfree(ring);
}

/** @brief Release a disabled slot or one retained until the controller stopped. */
void xhci_free_virt_device(struct xhci_hcd *xhci, unsigned int slot_id)
{
    unsigned long flags;
    spin_lock_irqsave(&xhci->lock, flags);
    struct xhci_virt_device *vdev = xhci->devs[slot_id];
    xhci->devs[slot_id] = NULL;
    if (vdev) ((__le64 *)xhci->dcbaa.cpu)[slot_id] = 0;
    spin_unlock_irqrestore(&xhci->lock, flags);
    if (!vdev) return;
    for (unsigned int i = 0; i < 31; ++i) {
        struct xhci_virt_ep *ep = &vdev->eps[i];
        xhci_ring_free(xhci, ep->ring);
        xhci_ring_free(xhci, ep->new_ring);
    }
    xhci_dma_release(&vdev->out_ctx);
    xhci_dma_release(&vdev->in_ctx);
    kfree(vdev);
}

void xhci_free_dev(struct usb_hcd *hcd, struct usb_device *udev)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    unsigned int slot = udev->slot_id;
    if (!slot || slot > xhci->max_slots) return;
    struct xhci_virt_device *vdev = xhci->devs[slot];
    if (!vdev || vdev->udev != udev) return;
    udev->slot_id = 0;
    udev->ep0.hcpriv = NULL;
    struct xhci_trb disable = { .control = XHCI_TRB_TYPE(10) | (slot << 24) };
    if (xhci_command(xhci, disable, NULL)) {
        /* Do not return context or ring storage without a Disable Slot
         * completion. The HC may still be fetching from the DCBAA. */
        vdev->udev = NULL;
        __atomic_store_n(&xhci->stop.failed, true, __ATOMIC_RELEASE);
        return;
    }
    xhci_free_virt_device(xhci, slot);
}

int xhci_alloc_dev(struct usb_hcd *hcd, struct usb_device *udev)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_hub *rhub = xhci_get_rhub(hcd);
    struct usb_device *root = udev;
    while (root->parent && root->parent->parent) root = root->parent;
    if (!root->portnum || root->portnum > rhub->num_ports) return 0;
    struct xhci_port *port = rhub->ports[root->portnum - 1];
    struct xhci_virt_device *vdev = kzalloc(sizeof(*vdev), GFP_KERNEL);
    if (!vdev) return 0;
    if (xhci_dma_alloc(xhci, &vdev->in_ctx, 1) || xhci_dma_alloc(xhci, &vdev->out_ctx, 1))
        goto fail;
    vdev->eps[0].ring = xhci_ring_alloc(xhci);
    if (!vdev->eps[0].ring) goto fail;
    vdev->rhub_port = port;
    vdev->udev = udev;
    for (unsigned int i = 0; i < 31; ++i) {
        struct xhci_virt_ep *ep = &vdev->eps[i];
        ep->vdev = vdev;
        ep->ep_index = i;
        INIT_LIST_HEAD(&ep->td_list);
    }
    struct xhci_trb enable = {
        .control = XHCI_TRB_TYPE(9) | ((u32)port->port_cap->slot_type << 16),
    };
    u8 slot = 0;
    if (xhci_command(xhci, enable, &slot)) goto fail;
    unsigned long flags;
    spin_lock_irqsave(&xhci->lock, flags);
    if (!slot || slot > xhci->max_slots || xhci->devs[slot]) {
        __atomic_store_n(&xhci->stop.failed, true, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&xhci->lock, flags);
        goto fail;
    }
    xhci->devs[slot] = vdev;
    udev->slot_id = vdev->slot_id = slot;
    vdev->eps[0].ep = &udev->ep0;
    udev->ep0.hcpriv = &vdev->eps[0];
    ((__le64 *)xhci->dcbaa.cpu)[slot] = cpu_to_le64(vdev->out_ctx.physical);
    spin_unlock_irqrestore(&xhci->lock, flags);
    return 1;
fail:
    xhci_ring_free(xhci, vdev->eps[0].ring);
    xhci_dma_release(&vdev->out_ctx);
    xhci_dma_release(&vdev->in_ctx);
    kfree(vdev);
    return 0;
}

/* Direct connections use the speed ID reported in PORTSC. A device behind
 * a hub may run at a different speed from its upstream link. */
static u8 xhci_get_speed_id(struct xhci_virt_device *vdev)
{
    struct xhci_port *port = vdev->rhub_port;
    struct usb_device *udev = vdev->udev;
    if (!udev->parent->parent) {
        unsigned int id = (readl(port->addr) >> 10) & 15;
        if (!(port->port_cap->valid_speeds & BIT(id))) return 0;
        if (udev->speed == USB_SPEED_SUPER && port->port_cap->speeds[id] == USB_SPEED_SUPER_PLUS)
            udev->speed = USB_SPEED_SUPER_PLUS;
        return port->port_cap->speeds[id] == udev->speed ? id : 0;
    }
    for (unsigned int id = 1; id <= 15; ++id)
        if (port->port_cap->speeds[id] == udev->speed) return id;
    return 0;
}

static int context_command(struct xhci_hcd *xhci, struct xhci_virt_device *vdev, u32 cmd)
{
    struct xhci_trb trb = {
        .lo = (u32)vdev->in_ctx.physical, .hi = vdev->in_ctx.physical >> 32,
        .control = cmd | ((u32)vdev->slot_id << 24),
    };
    dma_wmb();
    return xhci_command(xhci, trb, NULL);
}

static int xhci_setup_device(struct usb_hcd *hcd, struct usb_device *udev, bool bsr)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_virt_device *vdev = xhci->devs[udev->slot_id];
    if (!vdev || vdev->udev != udev) return -ENODEV;
    vdev->speed_id = xhci_get_speed_id(vdev);
    if (!vdev->speed_id) return -EPROTO;
    struct xhci_ring *ring = vdev->eps[0].ring;
    u32 *input = vdev->in_ctx.cpu;
    int rc = xhci_context_address(input, 4096, xhci->stride, vdev->speed_id,
                                  vdev->rhub_port->hw_portnum + 1,
                                  usb_endpoint_maxp(&udev->ep0.desc), ring->dma);
    if (rc) return rc;
    unsigned int stride = xhci->stride / sizeof(u32);
    u32 *slot = input + stride;
    slot[0] |= udev->route & 0xfffff;
    if (udev->tt && udev->tt->hub) {
        slot[2] = udev->tt->hub->slot_id | (udev->ttport << 8);
        if (udev->tt->multi) slot[0] |= BIT(25);
    }
    /* An earlier BSR address command may have consumed an EP0 transfer. */
    u64 dequeue = (ring->dma + 16u * ring->producer) | ring->cycle;
    input[2 * stride + 2] = (u32)dequeue;
    input[2 * stride + 3] = dequeue >> 32;
    rc = context_command(xhci, vdev, XHCI_TRB_TYPE(11) | (bsr ? BIT(9) : 0));
    if (rc || bsr) return rc;
    dma_rmb();
    udev->devaddr = ((u32 *)vdev->out_ctx.cpu)[3] & 255u;
    return udev->devaddr ? 0 : -EPROTO;
}

int xhci_enable_device(struct usb_hcd *hcd, struct usb_device *udev)
{
    return xhci_setup_device(hcd, udev, true);
}

int xhci_address_device(struct usb_hcd *hcd, struct usb_device *udev, unsigned int timeout)
{
    (void)timeout;
    return xhci_setup_device(hcd, udev, false);
}

static u32 *copy_slot(struct xhci_hcd *xhci, struct xhci_virt_device *vdev)
{
    u32 *input = vdev->in_ctx.cpu;
    u32 *slot = input + xhci->stride / sizeof(u32);
    memset(input, 0, 4096);
    input[1] = 1;
    dma_rmb();
    memcpy(slot, vdev->out_ctx.cpu, 3 * sizeof(u32));
    return slot;
}

int xhci_update_hub_device(struct usb_hcd *hcd, struct usb_device *udev, struct usb_tt *tt,
                           gfp_t flags)
{
    (void)flags;
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_virt_device *vdev = xhci->devs[udev->slot_id];
    if (!vdev || !udev->maxchild) return -ENODEV;
    u32 *slot = copy_slot(xhci, vdev);
    slot[0] |= BIT(26);
    if (tt->multi) slot[0] |= BIT(25);
    slot[1] = (slot[1] & 0xffffff) | ((u32)udev->maxchild << 24);
    if (udev->speed == USB_SPEED_HIGH && tt->think_time)
        slot[2] = (slot[2] & ~(3u << 16)) | (((tt->think_time / 666 - 1) & 3) << 16);
    return context_command(xhci, vdev, XHCI_TRB_TYPE(12));
}

int xhci_drop_endpoint(struct usb_hcd *hcd, struct usb_device *udev, struct usb_host_endpoint *host)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_virt_device *vdev = xhci->devs[udev->slot_id];
    unsigned int index = xhci_get_endpoint_index(&host->desc);
    if (!vdev || !index || index >= 31) return -EINVAL;
    struct xhci_virt_ep *ep = &vdev->eps[index];
    if (!ep->ring) return 0;
    if (ep->ep != host || !list_empty(&ep->td_list)) return -EBUSY;
    vdev->drop_flags |= BIT(index + 1);
    return 0;
}

int xhci_add_endpoint(struct usb_hcd *hcd, struct usb_device *udev, struct usb_host_endpoint *host)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_virt_device *vdev = xhci->devs[udev->slot_id];
    unsigned int index = xhci_get_endpoint_index(&host->desc);
    if (!vdev || !index || index >= 31) return -EINVAL;
    if (!usb_endpoint_xfer_bulk(&host->desc) && !usb_endpoint_xfer_int(&host->desc))
        return -EOPNOTSUPP;
    struct xhci_virt_ep *ep = &vdev->eps[index];
    if (ep->new_ring || (ep->ring && !(vdev->drop_flags & BIT(index + 1)))) return -EBUSY;
    ep->new_ring = xhci_ring_alloc(xhci);
    if (!ep->new_ring) return -ENOMEM;
    ep->new_ep = host;
    vdev->add_flags |= BIT(index + 1);
    return 0;
}

/** @brief Abandon uncommitted rings without modifying the current schedule. */
void xhci_reset_bandwidth(struct usb_hcd *hcd, struct usb_device *udev)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_virt_device *vdev = xhci->devs[udev->slot_id];
    if (!vdev || __atomic_load_n(&xhci->stop.failed, __ATOMIC_ACQUIRE)) return;
    for (unsigned int i = 1; i < 31; ++i) {
        struct xhci_virt_ep *ep = &vdev->eps[i];
        xhci_ring_free(xhci, ep->new_ring);
        ep->new_ring = NULL;
        ep->new_ep = NULL;
    }
    vdev->add_flags = vdev->drop_flags = 0;
}

/* add/drop merely stage a transaction. The old buffers remain controller
 * owned until a successful Configure Endpoint command changes the schedule. */
int xhci_check_bandwidth(struct usb_hcd *hcd, struct usb_device *udev)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_virt_device *vdev = xhci->devs[udev->slot_id];
    if (!vdev) return -ENODEV;
    u32 changed = vdev->add_flags | vdev->drop_flags;
    if (!changed) return 0;
    u32 *input = vdev->in_ctx.cpu;
    u32 *slot = copy_slot(xhci, vdev);
    input[0] = vdev->drop_flags;
    unsigned int max_dci = 1;
    for (unsigned int i = 1; i < 31; ++i) {
        struct xhci_virt_ep *ep = &vdev->eps[i];
        if (ep->new_ring) {
            bool intr = usb_endpoint_xfer_int(&ep->new_ep->desc);
            int rc = xhci_context_endpoint(input, 4096, xhci->stride, udev->speed,
                                           ep->new_ep, intr, ep->new_ring->dma);
            if (rc) return rc;
            max_dci = i + 1;
        } else if (ep->ring && !(input[0] & BIT(i + 1))) max_dci = i + 1;
    }
    slot[0] = (slot[0] & ~(31u << 27)) | (max_dci << 27);
    int rc = context_command(xhci, vdev, XHCI_TRB_TYPE(12));
    if (rc) return rc;
    for (unsigned int i = 1; i < 31; ++i) {
        if (!(changed & BIT(i + 1))) continue;
        struct xhci_virt_ep *ep = &vdev->eps[i];
        unsigned long flags;
        spin_lock_irqsave(&xhci->lock, flags);
        struct xhci_ring *old = ep->ring;
        if (ep->ep) ep->ep->hcpriv = NULL;
        ep->ep = ep->new_ep;
        ep->ring = ep->new_ring;
        ep->new_ep = NULL;
        ep->new_ring = NULL;
        ep->ep_state = 0;
        if (ep->ep) ep->ep->hcpriv = ep;
        spin_unlock_irqrestore(&xhci->lock, flags);
        xhci_ring_free(xhci, old);
    }
    vdev->add_flags = vdev->drop_flags = 0;
    return 0;
}

void xhci_endpoint_reset(struct usb_hcd *hcd, struct usb_host_endpoint *host)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_virt_ep *ep = host->hcpriv;
    if (!ep || !ep->vdev || !ep->ring) return;
    struct xhci_virt_device *vdev = ep->vdev;
    if (!ep->ep_index) {
        if (vdev->udev->speed != USB_SPEED_FULL) return;
        unsigned int stride = xhci->stride / sizeof(u32);
        u32 *input = vdev->in_ctx.cpu;
        memset(input, 0, 4096);
        input[1] = BIT(1);
        input[2 * stride + 1] = (u32)usb_endpoint_maxp(&host->desc) << 16;
        if (context_command(xhci, vdev, XHCI_TRB_TYPE(13)))
            pr_warn("[usb] %s failed to update EP0 maximum packet size\n", dev_name(&vdev->udev->dev));
        return;
    }
    if (!host->enabled || !list_empty(&ep->td_list)) return;
    /* ClearFeature(ENDPOINT_HALT) resets the device's toggle. A fresh ring
     * resets the HC's matching data sequence even if there was no stall. */
    mutex_lock(hcd->bandwidth_mutex);
    int rc = xhci_drop_endpoint(hcd, vdev->udev, host);
    if (!rc) rc = xhci_add_endpoint(hcd, vdev->udev, host);
    if (!rc) rc = xhci_check_bandwidth(hcd, vdev->udev);
    if (rc) xhci_reset_bandwidth(hcd, vdev->udev);
    mutex_unlock(hcd->bandwidth_mutex);
}
