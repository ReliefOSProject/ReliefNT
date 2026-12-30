/* SPDX-License-Identifier: Apache-2.0 */
#include "uhci-hcd.h"

/* A frame enters the longest interval due and follows the shorter intervals
 * down to the control/bulk list. Periodic TDs advance once per traversal. */
void uhci_init_schedule(struct uhci_hcd *uhci)
{
    struct uhci_schedule *s = uhci->schedule;
    u32 addr = uhci->frame_dma_handle + offsetof(struct uhci_schedule, skelqh);
    for (unsigned int i = 0; i < UHCI_NUM_SKELQH; ++i) {
        s->skelqh[i].element = cpu_to_le32(UHCI_PTR_TERM);
        s->skelqh[i].link = cpu_to_le32(i ? ((addr + (i - 1) * sizeof(*s->skelqh)) | UHCI_PTR_QH)
                                          : UHCI_PTR_TERM);
    }
    for (unsigned int frame = 0; frame < UHCI_NUMFRAMES; ++frame) {
        unsigned int level = __builtin_ctz(frame | BIT(UHCI_NUM_SKELQH - 1));
        s->frame[frame] = cpu_to_le32((addr + level * sizeof(*s->skelqh)) | UHCI_PTR_QH);
    }
    dma_wmb();
}

static void uhci_retire(struct uhci_hcd *uhci, struct uhci_dma *dma)
{
    dma_wmb();
    dma->frame = uhci_readw(uhci, USBFRNUM);
    list_add_tail(&dma->node, &uhci->retired);
}

static void uhci_free_dma(struct uhci_hcd *uhci, struct uhci_dma *dma)
{
    dma_free_coherent(uhci_to_hcd(uhci)->self.sysdev, dma->size, dma->cpu, dma->handle);
}

/* The controller may already have fetched a link when software removes it.
 * Do not reuse the target's DMA memory until a frame boundary or a full halt. */
static void uhci_reap(struct uhci_hcd *uhci, bool halted)
{
    struct uhci_dma *dma, *next;
    unsigned int frame = uhci_readw(uhci, USBFRNUM);
    list_for_each_entry_safe(dma, next, &uhci->retired, node) {
        if (!halted && frame == dma->frame) continue;
        list_del(&dma->node);
        uhci_free_dma(uhci, dma);
    }
}

void uhci_free_schedule(struct uhci_hcd *uhci)
{
    struct uhci_qh *qh, *next;
    list_for_each_entry_safe(qh, next, &uhci->qh_list, node) {
        list_del(&qh->node);
        uhci_free_dma(uhci, &qh->dma);
    }
    uhci_reap(uhci, true);
}

static struct uhci_qh *uhci_alloc_qh(struct uhci_hcd *uhci, struct urb *urb)
{
    struct usb_hcd *hcd = uhci_to_hcd(uhci);
    dma_addr_t addr;
    struct uhci_qh *qh = dma_alloc_coherent(hcd->self.sysdev, sizeof(*qh), &addr, GFP_ATOMIC);
    if (!qh) return NULL;
    qh->dma = (struct uhci_dma){.cpu = qh, .handle = addr, .size = sizeof(*qh)};
    qh->ep = urb->ep;
    qh->ep->hcpriv = qh;
    qh->skel = usb_pipeint(urb->pipe) ? __builtin_ctz((unsigned int)urb->interval) : 0;
    struct uhci_qh_hw *head = &uhci->schedule->skelqh[qh->skel];
    qh->hw.link = head->link;
    qh->hw.element = cpu_to_le32(UHCI_PTR_TERM);
    list_add(&qh->node, &uhci->qh_list);
    dma_wmb();
    head->link = cpu_to_le32(addr | UHCI_PTR_QH);
    return qh;
}

void uhci_endpoint_disable(struct usb_hcd *hcd, struct usb_host_endpoint *ep)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    unsigned long flags;
    spin_lock_irqsave(&uhci->lock, flags);
    struct uhci_qh *qh = ep->hcpriv;
    if (qh) {
        struct uhci_qh_hw *prev = &uhci->schedule->skelqh[qh->skel];
        struct uhci_qh *cur;
        list_for_each_entry(cur, &uhci->qh_list, node) {
            if (cur == qh) break;
            if (cur->skel == qh->skel) prev = &cur->hw;
        }
        prev->link = qh->hw.link;
        ep->hcpriv = NULL;
        list_del(&qh->node);
        uhci_retire(uhci, &qh->dma);
    }
    spin_unlock_irqrestore(&uhci->lock, flags);
}

static u32 td_address(struct urb_priv *p, unsigned int i)
{
    return p->dma.handle + offsetof(struct urb_priv, td) + i * sizeof(struct uhci_td);
}

static struct urb_priv *uhci_alloc_urb_priv(struct usb_hcd *hcd, struct urb *urb, gfp_t flags)
{
    unsigned int len = urb->transfer_buffer_length;
    unsigned int maxpacket = usb_endpoint_maxp(&urb->ep->desc);
    unsigned int count = (len + maxpacket - 1) / maxpacket;
    if (usb_pipecontrol(urb->pipe)) count += 2;
    else if (!len || (usb_pipebulk(urb->pipe) && usb_urb_dir_out(urb) &&
                     (urb->transfer_flags & URB_ZERO_PACKET) && !(len % maxpacket))) ++count;
    size_t bytes = sizeof(struct urb_priv) + (size_t)count * sizeof(struct uhci_td);
    if (bytes > UINT32_MAX) return NULL;
    dma_addr_t address;
    struct urb_priv *p = dma_alloc_coherent(hcd->self.sysdev, bytes, &address, flags);
    if (!p) return NULL;
    p->dma = (struct uhci_dma){.cpu = p, .handle = address, .size = bytes};
    p->urb = urb;
    p->ntd = count;
    return p;
}

static void uhci_queue_urb(struct uhci_qh *qh, struct urb_priv *p)
{
    struct urb *urb = p->urb;
    unsigned int pipe = urb->pipe;
    bool control = usb_pipecontrol(pipe);
    bool in = usb_urb_dir_in(urb);
    unsigned int ep = usb_pipeendpoint(pipe);
    unsigned int toggle = control ? 1 : usb_gettoggle(urb->dev, ep, !in);
    unsigned int max = usb_endpoint_maxp(&urb->ep->desc);
    unsigned int offset = 0;
    u32 data = urb->transfer_dma;
    u32 bits = TD_CTRL_ACTIVE | TD_CTRL_C_ERR_MASK;
    if (urb->dev->speed == USB_SPEED_LOW) bits |= TD_CTRL_LS;
    for (unsigned int i = 0; i < p->ntd; ++i) {
        struct uhci_td *td = &p->td[i];
        bool last = i + 1 == p->ntd;
        unsigned int status = bits | (last ? TD_CTRL_IOC : 0);
        unsigned int pid, len, dt, buffer;
        if (control && !i) {
            pid = USB_PID_SETUP;
            len = sizeof(struct usb_ctrlrequest);
            dt = 0;
            buffer = urb->setup_dma;
        } else if (control && last) {
            pid = in ? USB_PID_OUT : USB_PID_IN;
            dt = 1;
            len = buffer = 0;
        } else {
            pid = in ? USB_PID_IN : USB_PID_OUT;
            len = urb->transfer_buffer_length - offset;
            if (len > max) len = max;
            buffer = len ? data + offset : 0;
            dt = toggle;
            toggle ^= 1;
            offset += len;
            if (in && offset < urb->transfer_buffer_length) status |= TD_CTRL_SPD;
        }
        td->buffer = cpu_to_le32(buffer);
        td->token = cpu_to_le32(pid | ((u32)urb->dev->devaddr << 8) | (ep << 15) |
                                (dt << 19) | (((len - 1) & 0x7ffu) << 21));
        td->status = cpu_to_le32(status);
        td->link = cpu_to_le32(last ? UHCI_PTR_TERM :
                                td_address(p, i + 1) | (usb_pipeint(pipe) ? 0 : UHCI_PTR_DEPTH));
    }
    qh->active = p;
    dma_wmb();
    qh->hw.element = cpu_to_le32(td_address(p, 0));
}

static void uhci_start_next(struct uhci_hcd *uhci, struct uhci_qh *qh)
{
    if (qh->active || !uhci->running || !qh->ep->enabled) return;
    if (qh->unlinking) {
        if (qh->unlink_frame == uhci_readw(uhci, USBFRNUM)) return;
        qh->hw.element = cpu_to_le32(UHCI_PTR_TERM);
        qh->unlinking = false;
    }
    struct urb *urb = list_first_entry_or_null(&qh->ep->urb_list, struct urb, urb_list);
    if (urb) uhci_queue_urb(qh, urb->hcpriv);
}

int uhci_urb_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t flags)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    if (usb_pipeisoc(urb->pipe) || urb->num_sgs) return -EOPNOTSUPP;
    if (urb->transfer_buffer_length &&
        (urb->transfer_dma > UINT32_MAX ||
         urb->transfer_buffer_length - 1 > UINT32_MAX - urb->transfer_dma)) return -EOVERFLOW;
    struct urb_priv *p = uhci_alloc_urb_priv(hcd, urb, flags);
    if (!p) return -ENOMEM;
    unsigned long irqflags;
    spin_lock_irqsave(&uhci->lock, irqflags);
    int rc = uhci->running ? usb_hcd_link_urb_to_ep(hcd, urb) : -ESHUTDOWN;
    if (!rc) {
        struct uhci_qh *qh = urb->ep->hcpriv;
        if (!qh) qh = uhci_alloc_qh(uhci, urb);
        if (!qh) {
            usb_hcd_unlink_urb_from_ep(hcd, urb);
            rc = -ENOMEM;
        } else {
            urb->hcpriv = p;
            uhci_start_next(uhci, qh);
        }
    }
    spin_unlock_irqrestore(&uhci->lock, irqflags);
    if (rc) uhci_free_dma(uhci, &p->dma);
    return rc;
}

static int uhci_td_result(u32 status, unsigned int pid)
{
    if (status & TD_CTRL_STALLED) return -EPIPE;
    if (status & TD_CTRL_BABBLE) return -EOVERFLOW;
    if (status & TD_CTRL_DBUFERR) return pid == USB_PID_IN ? -ENOSR : -ECOMM;
    if (status & TD_CTRL_BITSTUFF) return -EPROTO;
    if (status & TD_CTRL_CRCTIMEO) return pid == USB_PID_IN ? -EILSEQ : -EPROTO;
    return 0;
}

/* Consume only descriptors the HC handed back. A short control IN still
 * requires the status handshake, even if it skipped several data TDs. */
static int uhci_result_common(struct uhci_qh *qh)
{
    struct urb_priv *p = qh->active;
    struct urb *urb = p->urb;
    bool control = usb_pipecontrol(urb->pipe);
    while (p->cursor < p->ntd) {
        unsigned int i = p->cursor;
        struct uhci_td *td = &p->td[i];
        u32 status = le32_to_cpu(td->status);
        if (status & TD_CTRL_ACTIVE) return -EINPROGRESS;
        dma_rmb();
        u32 token = le32_to_cpu(td->token);
        int error = uhci_td_result(status, token & 0xff);
        if (error) return error;
        ++p->cursor;
        if (control && (!i || p->cursor == p->ntd)) continue;
        unsigned int actual = (status + 1) & 0x7ffu;
        unsigned int requested = ((token >> 21) + 1) & 0x7ffu;
        if (actual > requested) return -EOVERFLOW;
        urb->actual_length += actual;
        if (!control)
            usb_settoggle(urb->dev, usb_pipeendpoint(urb->pipe), usb_urb_dir_out(urb),
                          1u ^ ((token >> 19) & 1u));
        if (actual < requested) {
            if (!usb_urb_dir_in(urb)) return -EPROTO;
            if (!control) break;
            if (p->cursor != p->ntd - 1) {
                p->cursor = p->ntd - 1;
                dma_wmb();
                qh->hw.element = cpu_to_le32(td_address(p, p->cursor));
                return -EINPROGRESS;
            }
        }
    }
    return 0;
}

static void uhci_unlink_active(struct uhci_hcd *uhci, struct uhci_qh *qh)
{
    qh->hw.element = cpu_to_le32(UHCI_PTR_TERM);
    dma_wmb();
    qh->unlinking = true;
    qh->unlink_frame = uhci_readw(uhci, USBFRNUM);
}

static void uhci_finish_urb(struct uhci_hcd *uhci, struct urb_priv *p, int status)
{
    struct urb *urb = p->urb;
    struct uhci_qh *qh = urb->ep->hcpriv;
    if (qh->active == p) {
        if (!qh->unlinking) uhci_unlink_active(uhci, qh);
        qh->active = NULL;
    }
    p->result = status;
    usb_hcd_unlink_urb_from_ep(uhci_to_hcd(uhci), urb);
    uhci_start_next(uhci, qh);
}

static void uhci_giveback(struct uhci_hcd *uhci, struct urb_priv *p)
{
    struct urb *urb = p->urb;
    int status = p->result;
    unsigned long flags;
    spin_lock_irqsave(&uhci->lock, flags);
    uhci_retire(uhci, &p->dma);
    spin_unlock_irqrestore(&uhci->lock, flags);
    usb_hcd_giveback_urb(uhci_to_hcd(uhci), urb, status);
}

void uhci_scan_schedule(struct uhci_hcd *uhci)
{
    LIST_HEAD(done);
    unsigned long flags;
    spin_lock_irqsave(&uhci->lock, flags);
    uhci_reap(uhci, false);
    struct uhci_qh *qh;
    list_for_each_entry(qh, &uhci->qh_list, node) {
        struct urb_priv *p = qh->active;
        if (!p) {
            uhci_start_next(uhci, qh);
            continue;
        }
        int rc;
        if (qh->unlinking) {
            if (uhci->running && qh->unlink_frame == uhci_readw(uhci, USBFRNUM)) continue;
            rc = p->urb->unlinked;
        } else {
            rc = uhci_result_common(qh);
            if (rc == -EINPROGRESS) continue;
        }
        uhci_finish_urb(uhci, p, rc);
        list_add_tail(&p->dma.node, &done);
    }
    spin_unlock_irqrestore(&uhci->lock, flags);
    while (!list_empty(&done)) {
        struct urb_priv *p = list_first_entry(&done, struct urb_priv, dma.node);
        list_del(&p->dma.node);
        uhci_giveback(uhci, p);
    }
}

int uhci_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    struct urb_priv *done = NULL;
    unsigned long flags;
    spin_lock_irqsave(&uhci->lock, flags);
    int rc = usb_hcd_check_unlink_urb(hcd, urb, status);
    if (!rc) {
        struct uhci_qh *qh = urb->ep->hcpriv;
        struct urb_priv *p = urb->hcpriv;
        if (qh->active == p && uhci->running) {
            uhci_unlink_active(uhci, qh);
            if (HCD_RH_RUNNING(hcd)) {
                mod_timer(&hcd->rh_timer, jiffies + 1);
                goto unlock;
            }
            /* The polling timer has already stopped during HCD removal. */
            for (unsigned int i = 0; i < 200 && qh->unlink_frame == uhci_readw(uhci, USBFRNUM); ++i)
                udelay(10);
        }
        uhci_finish_urb(uhci, p, status);
        done = p;
    }
unlock:
    spin_unlock_irqrestore(&uhci->lock, flags);
    if (done) uhci_giveback(uhci, done);
    return rc;
}
