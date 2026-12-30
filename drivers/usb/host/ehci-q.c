/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include "ehci.h"

/** @brief Translate only this controller's retained coherent DMA allocation. */
uint32_t ehci_bus(const struct ehci_hcd *controller, const void *pointer)
{
    uintptr_t start = (uintptr_t)controller->dma, address = (uintptr_t)pointer;
    if (!start || address < start || address - start >= sizeof(*controller->dma) ||
        controller->dma_phys > UINT32_MAX - (address - start)) return 0;
    return controller->dma_phys + address - start;
}

/** @brief Prepare a detached QH with explicit data-toggle and split-transaction routing. */
void ehci_qh_prepare(struct ehci_qh_hw *qh, const struct usb_device *device,
                     uint8_t endpoint, uint16_t packet, bool control)
{
    *qh = (struct ehci_qh_hw){.link = EHCI_TERMINATE, .next = EHCI_TERMINATE,
        .alternate = EHCI_TERMINATE, .characteristics = device->devaddr |
            (uint32_t)(endpoint & 15u) << 8 | (device->speed == USB_SPEED_HIGH ? 2u : device->speed == USB_SPEED_LOW ? 1u : 0u) << 12 |
            1u << 14 | (uint32_t)packet << 16,
        .capabilities = 1u << 30 | (uint32_t)(device->tt ? device->tt->hub->devaddr : 0) << 16 |
                        (uint32_t)device->ttport << 23};
    /* Keep NAK reload disabled for full/low-speed split transactions. */
    if (device->speed == USB_SPEED_HIGH) qh->characteristics |= 4u << 28;
    else if (control) qh->characteristics |= 1u << 27;
}

/** @brief Set controller-owned empty schedules before enabling hardware DMA. */
void ehci_schedule_init(struct ehci_hcd *controller)
{
    struct ehci_dma *dma = controller->dma;
    struct usb_device idle = {.speed = USB_SPEED_HIGH};
    ehci_qh_prepare(&dma->head, &idle, 0, 64, false);
    dma->head.characteristics |= 1u << 15;
    dma->head.token = EHCI_TD_HALTED;
    dma->head.link = ehci_bus(controller, &dma->head) | EHCI_LINK_QH;
    for (unsigned i = 0; i < EHCI_FRAME_COUNT; ++i) dma->frames[i] = EHCI_TERMINATE;
    ehci_write(controller, EHCI_SEGMENT, 0);
    ehci_write(controller, EHCI_PERIODIC, ehci_bus(controller, dma->frames));
    ehci_write(controller, EHCI_ASYNC, ehci_bus(controller, &dma->head));
    ehci_write(controller, EHCI_FRINDEX, 0);
}

/** @brief Change schedule enable only after observing the hardware handshake. */
int ehci_schedule_enable(struct ehci_hcd *controller, bool periodic, bool enabled)
{
    uint32_t command = periodic ? EHCI_PSE : EHCI_ASE, status = periodic ? EHCI_PSS : EHCI_ASS;
    int rc = ehci_wait(controller, EHCI_STATUS, status,
        ehci_read(controller, EHCI_CMD) & command ? status : 0, 100);
    if (!rc) {
        uint32_t value = ehci_read(controller, EHCI_CMD);
        ehci_write(controller, EHCI_CMD, enabled ? value | command : value & ~command);
        rc = ehci_wait(controller, EHCI_STATUS, status, enabled ? status : 0, 100);
    }
    if (rc) __atomic_store_n(&controller->failed, true, __ATOMIC_RELEASE);
    return rc;
}


/* Each request owns its hardware QH and qTDs. The USB core owns DMA
 * mappings and the software queue head lives for the endpoint lifetime. */
struct ehci_urb {
    struct ehci_qh_hw hw;
    dma_addr_t dma;
    size_t size;
    struct list_head done;
    struct urb *urb;
    int status;
    unsigned int count;
    struct ehci_qtd td[];
};

static u32 ehci_td_addr(struct ehci_urb *req, unsigned int i)
{
    return req->dma + offsetof(struct ehci_urb, td) + i * sizeof(*req->td);
}

static struct ehci_urb *ehci_alloc_urb(struct usb_hcd *hcd, struct urb *urb, gfp_t flags)
{
    unsigned int length = urb->transfer_buffer_length;
    unsigned int count = (length + 16383u) / 16384u;
    u16 packet = usb_endpoint_maxp(&urb->ep->desc);
    if (usb_pipecontrol(urb->pipe)) count += 2;
    else if (!length || (usb_pipebulk(urb->pipe) && usb_urb_dir_out(urb) && (urb->transfer_flags & URB_ZERO_PACKET) &&
                         !(length % packet))) ++count;
    size_t bytes = sizeof(struct ehci_urb) + count * sizeof(struct ehci_qtd);
    dma_addr_t dma;
    struct ehci_urb *req = dma_alloc_coherent(hcd->self.sysdev, bytes, &dma, flags);
    if (!req) return NULL;
    req->dma = dma;
    req->size = bytes;
    req->urb = urb;
    req->count = count;
    return req;
}

static void ehci_build_qtds(struct ehci_qh *qh, struct ehci_urb *req)
{
    struct urb *urb = req->urb;
    bool control = usb_pipecontrol(urb->pipe);
    bool in = usb_urb_dir_in(urb);
    unsigned int ep = usb_pipeendpoint(urb->pipe);
    unsigned int packet = usb_endpoint_maxp(&urb->ep->desc);
    unsigned int toggle = control ? 1 : usb_gettoggle(urb->dev, ep, !in);
    unsigned int offset = 0;
    for (unsigned int i = 0; i < req->count; ++i) {
        struct ehci_qtd *td = &req->td[i];
        bool last = i + 1 == req->count;
        u32 len, pid, addr, dt;
        td->next = last ? EHCI_TERMINATE : ehci_td_addr(req, i + 1);
        td->alternate = EHCI_TERMINATE;
        if (control && !i) {
            len = 8;
            addr = urb->setup_dma;
            pid = EHCI_PID_SETUP;
            dt = 0;
        } else if (control && last) {
            len = addr = 0;
            pid = in ? EHCI_PID_OUT : EHCI_PID_IN;
            dt = 1;
        } else {
            len = urb->transfer_buffer_length - offset;
            if (len > 16384) len = 16384;
            addr = len ? urb->transfer_dma + offset : 0;
            pid = in ? EHCI_PID_IN : EHCI_PID_OUT;
            dt = toggle;
            offset += len;
            toggle ^= ((len + packet - 1) / packet) & 1;
            if (control && in) td->alternate = ehci_td_addr(req, req->count - 1);
        }
        td->buffer[0] = addr;
        for (unsigned int j = 1; j < 5 && j * 4096 < len + (addr & 4095); ++j)
            td->buffer[j] = (addr & ~4095u) + j * 4096;
        td->reserved[0] = len;
        td->token = (dt << 31) | (len << 16) | (last ? BIT(15) : 0) |
                    EHCI_TD_CERR_MASK | (pid << 8) | EHCI_TD_ACTIVE;
    }
    ehci_qh_prepare(&req->hw, urb->dev, ep, packet, control);
    if (usb_pipeint(urb->pipe)) {
        req->hw.characteristics &= ~(15u << 28);
        req->hw.capabilities &= ~(3u << 30);
        req->hw.capabilities |= qh->smask | (u32)qh->cmask << 8 |
                                (u32)usb_endpoint_maxp_mult(&urb->ep->desc) << 30;
    } else if (!control && !in && urb->dev->speed == USB_SPEED_HIGH) req->hw.token = qh->ping;
    qh->hw = &req->hw;
    qh->qh_dma = req->dma;
    req->hw.next = ehci_td_addr(req, 0);
    qh->urb = urb;
}

static int ehci_init_qh(struct ehci_hcd *ehci, struct urb *urb)
{
    if (urb->ep->hcpriv) return 0;
    struct ehci_qh *qh = kzalloc(sizeof(*qh), GFP_ATOMIC);
    if (!qh) return -ENOMEM;
    qh->dev = urb->dev;
    qh->ep = urb->ep;
    if (usb_pipeint(urb->pipe)) {
        int rc = ehci_qh_schedule(ehci, qh);
        if (rc) { kfree(qh); return rc; }
    } else list_add_tail(&qh->node, &ehci->async);
    urb->ep->hcpriv = qh;
    return 0;
}

/* Publish only after the corresponding schedule status bit has cleared. */
static void ehci_relink(struct ehci_hcd *ehci, bool periodic)
{
    if (ehci->failed) return;
    struct ehci_qh_hw *prev = &ehci->dma->head;
    struct ehci_qh *qh;
    struct list_head *head = periodic ? &ehci->intr_qh_list : &ehci->async;
    list_for_each_entry(qh, head, node) {
        if (!qh->urb && qh->ep->enabled && !qh->clearing_tt) {
            struct urb *urb = list_first_entry_or_null(&qh->ep->urb_list, struct urb, urb_list);
            if (urb) ehci_build_qtds(qh, urb->hcpriv);
        }
        if (!qh->urb || periodic) continue;
        prev->link = qh->qh_dma | EHCI_LINK_QH;
        prev = qh->hw;
    }
    if (periodic) {
        ehci_periodic_rebuild(ehci);
        return;
    }
    prev->link = ehci_bus(ehci, &ehci->dma->head) | EHCI_LINK_QH;
    dma_wmb();
    if (prev != &ehci->dma->head) ehci_schedule_enable(ehci, false, true);
}

static int ehci_urb_result(struct ehci_urb *req, u8 *toggle)
{
    struct urb *urb = req->urb;
    bool control = usb_pipecontrol(urb->pipe);
    urb->actual_length = 0;
    for (unsigned int i = 0; i < req->count; ++i) {
        u32 token = req->td[i].token;
        if ((token & EHCI_TD_ACTIVE) && !(token & EHCI_TD_HALTED)) return -EINPROGRESS;
        dma_rmb();
        u32 len = req->td[i].reserved[0], remaining = (token >> 16) & 0x7fff;
        if (remaining > len) return -EOVERFLOW;
        if (!control || (i && i + 1 < req->count)) urb->actual_length += len - remaining;
        *toggle = token >> 31;
        if (token & (EHCI_TD_ERRORS | EHCI_TD_HALTED)) {
            if ((token & EHCI_TD_HALTED) && (token & EHCI_TD_CERR_MASK) &&
                !(token & (EHCI_TD_ERRORS & ~EHCI_TD_XACTERR))) return -EPIPE;
            if (token & BIT(4)) return -EOVERFLOW;
            if (token & BIT(5)) return usb_urb_dir_in(urb) ? -ENOSR : -ECOMM;
            return -EPROTO;
        }
        if (remaining) {
            if (!usb_urb_dir_in(urb)) return -EPROTO;
            if (!control) break;
            i = req->count - 2;
        }
    }
    return 0;
}

static void ehci_finish(struct ehci_hcd *ehci, struct ehci_urb *req, int status)
{
    struct urb *urb = req->urb;
    struct ehci_qh *qh = urb->ep->hcpriv;
    if (qh->urb == urb) {
        qh->urb = NULL;
        qh->hw = NULL;
        if (!usb_pipeint(urb->pipe) && status && status != -EPIPE && status != -ESHUTDOWN && status != -ENODEV &&
            urb->dev->tt && urb->ep->enabled && urb->dev->state != USB_STATE_NOTATTACHED)
            qh->clearing_tt = !usb_hub_clear_tt_buffer(urb);
    }
    req->status = status;
    usb_hcd_unlink_urb_from_ep(ehci_to_hcd(ehci), urb);
}

static void ehci_giveback(struct ehci_hcd *ehci, struct ehci_urb *req)
{
    struct usb_hcd *hcd = ehci_to_hcd(ehci);
    struct urb *urb = req->urb;
    int status = req->status;
    if (ehci->failed) {
        /* Before unmapping the payload, revoke bus mastering for a stuck schedule. */
        if (ehci_halt(ehci) || !pci_wait_for_pending_transaction(ehci->pdev))
            ehci->pdev->error_state = pci_channel_io_perm_failure;
        unsigned long flags;
        spin_lock_irqsave(&ehci->lock, flags);
        list_add_tail(&req->done, &ehci->retired);
        spin_unlock_irqrestore(&ehci->lock, flags);
        urb->actual_length = 0;
        status = -ESHUTDOWN;
    } else {
        dma_free_coherent(hcd->self.sysdev, req->size, req, req->dma);
    }
    usb_hcd_giveback_urb(hcd, urb, status);
}

void ehci_free_async(struct ehci_hcd *ehci)
{
    struct ehci_urb *req, *next;
    list_for_each_entry_safe(req, next, &ehci->retired, done) {
        list_del(&req->done);
        dma_free_coherent(ehci_to_hcd(ehci)->self.sysdev, req->size, req, req->dma);
    }
}

static void ehci_scan_schedule(struct ehci_hcd *ehci, bool periodic)
{
    LIST_HEAD(done);
    unsigned long flags;
    spin_lock_irqsave(&ehci->lock, flags);
    struct ehci_qh *qh;
    struct list_head *head = periodic ? &ehci->intr_qh_list : &ehci->async;
    list_for_each_entry(qh, head, node) {
        if (!qh->urb) continue;
        struct urb *urb = qh->urb;
        struct ehci_urb *req = urb->hcpriv;
        u8 toggle = 0;
        int rc = ehci->failed ? -ESHUTDOWN : ehci_urb_result(req, &toggle);
        if (rc == -EINPROGRESS) continue;
        if (list_empty(&done) && !ehci->failed) ehci_schedule_enable(ehci, periodic, false);
        if (!ehci->failed && !rc && !usb_pipecontrol(urb->pipe)) {
            usb_settoggle(urb->dev, usb_pipeendpoint(urb->pipe), usb_urb_dir_out(urb), toggle);
            qh->ping = req->hw.token & 1;
        }
        ehci_finish(ehci, req, rc);
        list_add_tail(&req->done, &done);
    }
    if (!list_empty(&done)) ehci_relink(ehci, periodic);
    spin_unlock_irqrestore(&ehci->lock, flags);
    while (!list_empty(&done)) {
        struct ehci_urb *req = list_first_entry(&done, struct ehci_urb, done);
        list_del(&req->done);
        ehci_giveback(ehci, req);
    }
}

void ehci_scan_async(struct ehci_hcd *ehci) { ehci_scan_schedule(ehci, false); }
void ehci_scan_intr(struct ehci_hcd *ehci) { ehci_scan_schedule(ehci, true); }

int ehci_urb_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t flags)
{
    if (urb->num_sgs || usb_pipeisoc(urb->pipe)) return -EOPNOTSUPP;
    bool periodic = usb_pipeint(urb->pipe);
    if (urb->transfer_buffer_length && (urb->transfer_dma > UINT32_MAX ||
        urb->transfer_buffer_length - 1 > UINT32_MAX - urb->transfer_dma)) return -EOVERFLOW;
    if (urb->dev->speed < USB_SPEED_HIGH && (!urb->dev->tt || !urb->dev->ttport))
        return -ENODEV;
    struct ehci_hcd *ehci = hcd_to_ehci(hcd);
    struct ehci_urb *req = ehci_alloc_urb(hcd, urb, flags);
    if (!req) return -ENOMEM;
    unsigned long irqflags;
    spin_lock_irqsave(&ehci->lock, irqflags);
    int rc = ehci->failed ? -ESHUTDOWN : usb_hcd_link_urb_to_ep(hcd, urb);
    if (!rc) {
        rc = ehci_init_qh(ehci, urb);
        if (!rc) {
            struct ehci_qh *qh = urb->ep->hcpriv;
            urb->hcpriv = req;
            if (!qh->urb && !qh->clearing_tt) {
                rc = ehci_schedule_enable(ehci, periodic, false);
                if (!rc) ehci_relink(ehci, periodic);
            }
        }
        if (rc) usb_hcd_unlink_urb_from_ep(hcd, urb);
    }
    spin_unlock_irqrestore(&ehci->lock, irqflags);
    if (rc) dma_free_coherent(hcd->self.sysdev, req->size, req, req->dma);
    return rc;
}

int ehci_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status)
{
    bool periodic = usb_pipeint(urb->pipe);
    struct ehci_hcd *ehci = hcd_to_ehci(hcd);
    unsigned long flags;
    spin_lock_irqsave(&ehci->lock, flags);
    int rc = usb_hcd_check_unlink_urb(hcd, urb, status);
    struct ehci_urb *req = urb->hcpriv;
    if (!rc) {
        struct ehci_qh *qh = urb->ep->hcpriv;
        bool active = qh->urb == urb;
        if (active && !ehci->failed) {
            ehci_schedule_enable(ehci, periodic, false);
            u8 toggle = 0;
            ehci_urb_result(req, &toggle);
        }
        ehci_finish(ehci, req, status);
        if (active) ehci_relink(ehci, periodic);
    }
    spin_unlock_irqrestore(&ehci->lock, flags);
    if (!rc) ehci_giveback(ehci, req);
    return rc;
}

void ehci_clear_tt_buffer_complete(struct usb_hcd *hcd, struct usb_host_endpoint *ep)
{
    struct ehci_hcd *ehci = hcd_to_ehci(hcd);
    unsigned long flags;
    spin_lock_irqsave(&ehci->lock, flags);
    struct ehci_qh *qh = ep->hcpriv;
    if (qh && qh->clearing_tt) {
        qh->clearing_tt = false;
        if (!list_empty(&ep->urb_list) && !ehci->failed &&
            !ehci_schedule_enable(ehci, false, false)) ehci_relink(ehci, false);
    }
    spin_unlock_irqrestore(&ehci->lock, flags);
}

static void ehci_reset_toggle(struct ehci_qh *qh)
{
    unsigned int n = usb_endpoint_num(&qh->ep->desc);
    usb_settoggle(qh->dev, n, usb_endpoint_dir_out(&qh->ep->desc), 0);
    if (usb_endpoint_xfer_control(&qh->ep->desc)) usb_settoggle(qh->dev, n, 0, 0);
    qh->ping = 0;
}

void ehci_endpoint_reset(struct usb_hcd *hcd, struct usb_host_endpoint *ep)
{
    struct ehci_hcd *ehci = hcd_to_ehci(hcd);
    unsigned long flags;
    spin_lock_irqsave(&ehci->lock, flags);
    if (ep->hcpriv) ehci_reset_toggle(ep->hcpriv);
    spin_unlock_irqrestore(&ehci->lock, flags);
}

void ehci_endpoint_disable(struct usb_hcd *hcd, struct usb_host_endpoint *ep)
{
    struct ehci_hcd *ehci = hcd_to_ehci(hcd);
    unsigned long flags;
    spin_lock_irqsave(&ehci->lock, flags);
    struct ehci_qh *qh = ep->hcpriv;
    if (qh) {
        ehci_reset_toggle(qh);
        list_del_init(&qh->node);
        ep->hcpriv = NULL;
    }
    spin_unlock_irqrestore(&ehci->lock, flags);
    kfree(qh);
}
