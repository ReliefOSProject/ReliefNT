/* SPDX-License-Identifier: Apache-2.0 */
#include "usb.h"
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <asm/processor.h>

static DEFINE_SPINLOCK(urb_lock);
static DECLARE_WAIT_QUEUE_HEAD(urb_kill_wait);

static void urb_destroy(struct kref *ref)
{
    struct urb *urb = container_of(ref, struct urb, kref);
    if (urb->transfer_flags & URB_FREE_BUFFER) kfree(urb->transfer_buffer);
    kfree(urb);
}

void usb_init_urb(struct urb *urb)
{
    memset(urb, 0, sizeof(*urb));
    kref_init(&urb->kref);
    INIT_LIST_HEAD(&urb->urb_list);
    INIT_LIST_HEAD(&urb->anchor_list);
}
EXPORT_SYMBOL_GPL(usb_init_urb);

struct urb *usb_alloc_urb(int iso_packets, gfp_t flags)
{
    if (iso_packets < 0) return NULL;
    size_t bytes = sizeof(struct urb) + (size_t)iso_packets * sizeof(struct usb_iso_packet_descriptor);
    struct urb *urb = kmalloc(bytes, flags);
    if (urb) usb_init_urb(urb);
    return urb;
}
EXPORT_SYMBOL_GPL(usb_alloc_urb);

struct urb *usb_get_urb(struct urb *urb)
{
    if (urb) kref_get(&urb->kref);
    return urb;
}
EXPORT_SYMBOL_GPL(usb_get_urb);
void usb_free_urb(struct urb *urb)
{
    if (urb) kref_put(&urb->kref, urb_destroy);
}
EXPORT_SYMBOL_GPL(usb_free_urb);

int usb_pipe_type_check(struct usb_device *dev, unsigned int pipe)
{
    static const u8 types[] = {
        [USB_ENDPOINT_XFER_CONTROL] = PIPE_CONTROL,
        [USB_ENDPOINT_XFER_ISOC] = PIPE_ISOCHRONOUS,
        [USB_ENDPOINT_XFER_BULK] = PIPE_BULK,
        [USB_ENDPOINT_XFER_INT] = PIPE_INTERRUPT,
    };
    struct usb_host_endpoint *ep = usb_pipe_endpoint(dev, pipe);
    return ep && usb_pipetype(pipe) == types[usb_endpoint_type(&ep->desc)] ? 0 : -EINVAL;
}
EXPORT_SYMBOL_GPL(usb_pipe_type_check);

int usb_urb_ep_type_check(const struct urb *urb)
{
    return usb_pipe_type_check(urb->dev, urb->pipe);
}
EXPORT_SYMBOL_GPL(usb_urb_ep_type_check);

static int urb_interval(struct urb *urb)
{
    unsigned int interval = urb->interval;
    if (urb->interval <= 0) return -EINVAL;
    switch (urb->dev->speed) {
    case USB_SPEED_SUPER_PLUS:
    case USB_SPEED_SUPER:
        if (interval > 32768) return -EINVAL;
        break;
    case USB_SPEED_HIGH:
        if (interval > 8192) interval = 8192;
        break;
    case USB_SPEED_LOW:
    case USB_SPEED_FULL:
        if (usb_endpoint_xfer_int(&urb->ep->desc) && interval > 255) return -EINVAL;
        if (interval > 1024) interval = 1024;
        break;
    default:
        return -EINVAL;
    }
    urb->interval = 1u << (31 - __builtin_clz(interval));
    return 0;
}

int usb_hcd_link_urb_to_ep(struct usb_hcd *hcd, struct urb *urb)
{
    unsigned long flags;
    spin_lock_irqsave(&urb_lock, flags);
    int rc = 0;
    if (atomic_read(&urb->reject)) rc = -EPERM;
    else if (__atomic_load_n(&urb->dev->state, __ATOMIC_ACQUIRE) == USB_STATE_NOTATTACHED)
        rc = -ENODEV;
    else if (!urb->ep->enabled) rc = -ENOENT;
    else if (!urb->dev->can_submit) rc = -EHOSTUNREACH;
    else if (!HCD_RH_RUNNING(hcd) || HCD_DEAD(hcd)) rc = -ESHUTDOWN;
    else if (!list_empty(&urb->urb_list)) rc = -EBUSY;
    else {
        urb->unlinked = 0;
        list_add_tail(&urb->urb_list, &urb->ep->urb_list);
    }
    spin_unlock_irqrestore(&urb_lock, flags);
    return rc;
}
EXPORT_SYMBOL_GPL(usb_hcd_link_urb_to_ep);

void usb_hcd_unlink_urb_from_ep(struct usb_hcd *hcd, struct urb *urb)
{
    (void)hcd;
    unsigned long flags;
    spin_lock_irqsave(&urb_lock, flags);
    list_del_init(&urb->urb_list);
    spin_unlock_irqrestore(&urb_lock, flags);
}
EXPORT_SYMBOL_GPL(usb_hcd_unlink_urb_from_ep);

int usb_hcd_check_unlink_urb(struct usb_hcd *hcd, struct urb *urb, int status)
{
    (void)hcd;
    unsigned long flags;
    spin_lock_irqsave(&urb_lock, flags);
    int rc = 0;
    if (list_empty(&urb->urb_list)) rc = -EIDRM;
    else if (urb->unlinked) rc = -EBUSY;
    else urb->unlinked = status;
    spin_unlock_irqrestore(&urb_lock, flags);
    return rc;
}
EXPORT_SYMBOL_GPL(usb_hcd_check_unlink_urb);

static void drop_submission(struct urb *urb)
{
    if (atomic_dec_and_test(&urb->use_count) && atomic_read(&urb->reject))
        wake_up_all(&urb_kill_wait);
    usb_free_urb(urb);
}

/** @brief Hand an unlinked request back once, allowing resubmission in its callback. */
void usb_hcd_giveback_urb(struct usb_hcd *hcd, struct urb *urb, int status)
{
    if (urb->dev->parent) {
        if (hcd->driver->unmap_urb_for_dma) hcd->driver->unmap_urb_for_dma(hcd, urb);
        else usb_hcd_unmap_urb_for_dma(hcd, urb);
    }
    urb->hcpriv = NULL;
    if (urb->unlinked) status = urb->unlinked;
    if (!status && (urb->transfer_flags & URB_SHORT_NOT_OK) &&
        urb->actual_length < urb->transfer_buffer_length) status = -EREMOTEIO;
    struct usb_anchor *anchor = urb->anchor;
    usb_anchor_suspend_wakeups(anchor);
    usb_unanchor_urb(urb);
    urb->status = status;
    urb->complete(urb);
    usb_anchor_resume_wakeups(anchor);
    drop_submission(urb);
}
EXPORT_SYMBOL_GPL(usb_hcd_giveback_urb);

/** @brief Validate and submit one USB request block to its host.
 * @param urb Caller-owned request. @param flags Allocation constraints.
 * @return Zero transfers one reference until completion. Failures never call complete.
 */
int usb_submit_urb(struct urb *urb, gfp_t flags)
{
    if (!urb || !urb->complete) return -EINVAL;
    if (urb->hcpriv) return -EBUSY;
    struct usb_device *dev = urb->dev;
    if (!dev || !dev->bus) return -ENODEV;
    enum usb_device_state state = __atomic_load_n(&dev->state, __ATOMIC_ACQUIRE);
    if (state < USB_STATE_DEFAULT) return -ENODEV;
    struct usb_host_endpoint *ep = usb_pipe_endpoint(dev, urb->pipe);
    if (!ep) return -ENOENT;
    bool in = usb_endpoint_dir_in(&ep->desc);
    if (usb_endpoint_xfer_control(&ep->desc)) {
        const struct usb_ctrlrequest *req = (void *)urb->setup_packet;
        if (!req) return -ENOEXEC;
        if (le16_to_cpu(req->wLength) != urb->transfer_buffer_length) return -EBADR;
        in = (req->bRequestType & USB_DIR_IN) && req->wLength;
    } else if (state < USB_STATE_CONFIGURED) return -ENODEV;
    if (!usb_endpoint_maxp(&ep->desc) || urb->transfer_buffer_length > INT32_MAX) return -EMSGSIZE;
    if (urb->transfer_buffer_length && !urb->transfer_buffer && !urb->num_sgs &&
        !(urb->transfer_flags & URB_NO_TRANSFER_DMA_MAP)) return -EINVAL;
    struct usb_hcd *hcd = bus_to_hcd(dev->bus);
    if (dev->parent && !hcd->driver->urb_enqueue) return -EOPNOTSUPP;
    urb->ep = ep;
    if (usb_endpoint_xfer_int(&ep->desc) || usb_endpoint_xfer_isoc(&ep->desc)) {
        int ret = urb_interval(urb);
        if (ret) return ret;
    }
    if (usb_endpoint_xfer_isoc(&ep->desc)) {
        if (urb->number_of_packets <= 0) return -EINVAL;
        unsigned int max = usb_endpoint_maxp(&ep->desc);
        if (dev->speed >= USB_SPEED_SUPER) max = le16_to_cpu(ep->ss_ep_comp.wBytesPerInterval);
        else if (dev->speed == USB_SPEED_HIGH) max *= usb_endpoint_maxp_mult(&ep->desc);
        for (int i = 0; i < urb->number_of_packets; ++i) {
            struct usb_iso_packet_descriptor *frame = &urb->iso_frame_desc[i];
            if (frame->length > max || frame->offset > urb->transfer_buffer_length ||
                frame->length > urb->transfer_buffer_length - frame->offset) return -EMSGSIZE;
            frame->actual_length = 0;
            frame->status = -EXDEV;
        }
    }
    urb->actual_length = 0;
    urb->status = -EINPROGRESS;
    urb->transfer_flags &= ~(URB_DIR_MASK | URB_DMA_MAP_SINGLE | URB_DMA_MAP_PAGE |
                             URB_DMA_MAP_SG | URB_MAP_LOCAL | URB_SETUP_MAP_SINGLE |
                             URB_SETUP_MAP_LOCAL | URB_DMA_SG_COMBINED);
    urb->transfer_flags |= in ? URB_DIR_IN : URB_DIR_OUT;
    usb_get_urb(urb);
    atomic_inc(&urb->use_count);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int rc;
    if (!dev->parent) rc = rh_urb_enqueue(hcd, urb);
    else {
        rc = hcd->driver->map_urb_for_dma ? hcd->driver->map_urb_for_dma(hcd, urb, flags) :
                                            usb_hcd_map_urb_for_dma(hcd, urb, flags);
        if (!rc) {
            rc = hcd->driver->urb_enqueue(hcd, urb, flags);
            if (rc) {
                if (hcd->driver->unmap_urb_for_dma) hcd->driver->unmap_urb_for_dma(hcd, urb);
                else usb_hcd_unmap_urb_for_dma(hcd, urb);
            }
        }
    }
    if (rc) {
        urb->hcpriv = NULL;
        drop_submission(urb);
    }
    return rc;
}
EXPORT_SYMBOL_GPL(usb_submit_urb);

static int unlink_urb(struct urb *urb, int status)
{
    if (!urb || !urb->dev || !urb->ep || !atomic_read(&urb->use_count)) return -EIDRM;
    struct usb_hcd *hcd = bus_to_hcd(urb->dev->bus);
    if (urb->dev->parent && !hcd->driver->urb_dequeue) return -EOPNOTSUPP;
    int rc = urb->dev->parent ? hcd->driver->urb_dequeue(hcd, urb, status)
                              : rh_urb_dequeue(hcd, urb, status);
    return rc ? rc : -EINPROGRESS;
}

int usb_unlink_urb(struct urb *urb) { return unlink_urb(urb, -ECONNRESET); }
EXPORT_SYMBOL_GPL(usb_unlink_urb);

void usb_kill_urb(struct urb *urb)
{
    if (!urb || !urb->dev || !urb->ep) return;
    atomic_inc(&urb->reject);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    unlink_urb(urb, -ENOENT);
    wait_event(urb_kill_wait, !atomic_read(&urb->use_count));
    atomic_dec(&urb->reject);
}
EXPORT_SYMBOL_GPL(usb_kill_urb);

/** @brief Reject future submissions without cancelling an active transfer. */
void usb_block_urb(struct urb *urb)
{
    if (urb) atomic_inc(&urb->reject);
}
EXPORT_SYMBOL_GPL(usb_block_urb);

/** @brief Prevent resubmission and wait for the completion callback to return. */
void usb_poison_urb(struct urb *urb)
{
    if (!urb) return;
    usb_block_urb(urb);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (urb->dev && urb->ep) {
        unlink_urb(urb, -ENOENT);
        wait_event(urb_kill_wait, !atomic_read(&urb->use_count));
    }
}
EXPORT_SYMBOL_GPL(usb_poison_urb);

void usb_unpoison_urb(struct urb *urb)
{
    if (urb) atomic_dec(&urb->reject);
}
EXPORT_SYMBOL_GPL(usb_unpoison_urb);

/** @brief Drain endpoint requests without holding the list lock across completion. */
void usb_hcd_flush_endpoint(struct usb_device *udev, struct usb_host_endpoint *ep)
{
    if (!udev || !ep) return;
    for (;;) {
        unsigned long flags;
        spin_lock_irqsave(&urb_lock, flags);
        struct urb *urb = list_empty(&ep->urb_list) ? NULL :
                          usb_get_urb(list_last_entry(&ep->urb_list, struct urb, urb_list));
        spin_unlock_irqrestore(&urb_lock, flags);
        if (!urb) return;
        usb_kill_urb(urb);
        usb_free_urb(urb);
    }
}

static bool anchor_idle(struct usb_anchor *anchor)
{
    unsigned long flags;
    spin_lock_irqsave(&anchor->lock, flags);
    bool idle = list_empty(&anchor->urb_list) && !atomic_read(&anchor->suspend_wakeups);
    spin_unlock_irqrestore(&anchor->lock, flags);
    return idle;
}

/** @brief Pin an URB on a driver's submission list until giveback or explicit removal. */
void usb_anchor_urb(struct urb *urb, struct usb_anchor *anchor)
{
    unsigned long flags;
    spin_lock_irqsave(&anchor->lock, flags);
    if (!urb->anchor) {
        usb_get_urb(urb);
        if (anchor->poisoned) usb_block_urb(urb);
        __atomic_store_n(&urb->anchor, anchor, __ATOMIC_RELEASE);
        list_add_tail(&urb->anchor_list, &anchor->urb_list);
    }
    spin_unlock_irqrestore(&anchor->lock, flags);
}
EXPORT_SYMBOL_GPL(usb_anchor_urb);

static void detach_urb(struct usb_anchor *anchor, struct urb *urb)
{
    list_del_init(&urb->anchor_list);
    __atomic_store_n(&urb->anchor, NULL, __ATOMIC_RELEASE);
    if (list_empty(&anchor->urb_list) && !atomic_read(&anchor->suspend_wakeups))
        wake_up_all(&anchor->wait);
}

void usb_unanchor_urb(struct urb *urb)
{
    struct usb_anchor *anchor = __atomic_load_n(&urb->anchor, __ATOMIC_ACQUIRE);
    if (!anchor) return;
    unsigned long flags;
    spin_lock_irqsave(&anchor->lock, flags);
    bool attached = urb->anchor == anchor;
    if (attached) detach_urb(anchor, urb);
    spin_unlock_irqrestore(&anchor->lock, flags);
    if (attached) usb_free_urb(urb);
}
EXPORT_SYMBOL_GPL(usb_unanchor_urb);

void usb_anchor_suspend_wakeups(struct usb_anchor *anchor)
{
    if (anchor) atomic_inc(&anchor->suspend_wakeups);
}
EXPORT_SYMBOL_GPL(usb_anchor_suspend_wakeups);

void usb_anchor_resume_wakeups(struct usb_anchor *anchor)
{
    if (!anchor) return;
    unsigned long flags;
    spin_lock_irqsave(&anchor->lock, flags);
    if (atomic_dec_and_test(&anchor->suspend_wakeups))
        wake_up_all(&anchor->wait);
    spin_unlock_irqrestore(&anchor->lock, flags);
}
EXPORT_SYMBOL_GPL(usb_anchor_resume_wakeups);

int usb_anchor_empty(struct usb_anchor *anchor)
{
    unsigned long flags;
    spin_lock_irqsave(&anchor->lock, flags);
    bool empty = list_empty(&anchor->urb_list);
    spin_unlock_irqrestore(&anchor->lock, flags);
    return empty;
}
EXPORT_SYMBOL_GPL(usb_anchor_empty);

int usb_wait_anchor_empty_timeout(struct usb_anchor *anchor, unsigned int timeout)
{
    return wait_event_timeout(anchor->wait, anchor_idle(anchor), msecs_to_jiffies(timeout));
}
EXPORT_SYMBOL_GPL(usb_wait_anchor_empty_timeout);

/** @brief Transfer the anchor's oldest reference to the caller. */
struct urb *usb_get_from_anchor(struct usb_anchor *anchor)
{
    unsigned long flags;
    spin_lock_irqsave(&anchor->lock, flags);
    struct urb *urb = list_first_entry_or_null(&anchor->urb_list, struct urb, anchor_list);
    if (urb) detach_urb(anchor, urb);
    spin_unlock_irqrestore(&anchor->lock, flags);
    return urb;
}
EXPORT_SYMBOL_GPL(usb_get_from_anchor);

void usb_scuttle_anchored_urbs(struct usb_anchor *anchor)
{
    struct urb *urb;
    while ((urb = usb_get_from_anchor(anchor))) usb_free_urb(urb);
}
EXPORT_SYMBOL_GPL(usb_scuttle_anchored_urbs);

void usb_unlink_anchored_urbs(struct usb_anchor *anchor)
{
    struct urb *urb;
    while ((urb = usb_get_from_anchor(anchor))) {
        usb_unlink_urb(urb);
        usb_free_urb(urb);
    }
}
EXPORT_SYMBOL_GPL(usb_unlink_anchored_urbs);

static void drain_anchor(struct usb_anchor *anchor, bool poison)
{
    for (;;) {
        unsigned long flags;
        spin_lock_irqsave(&anchor->lock, flags);
        if (poison) anchor->poisoned = 1;
        struct urb *urb = list_empty(&anchor->urb_list) ? NULL :
                          usb_get_urb(list_last_entry(&anchor->urb_list, struct urb, anchor_list));
        bool done = !urb && !atomic_read(&anchor->suspend_wakeups);
        spin_unlock_irqrestore(&anchor->lock, flags);
        if (done) return;
        if (!urb) {
            wait_event(anchor->wait, !atomic_read(&anchor->suspend_wakeups));
            continue;
        }
        if (poison) usb_poison_urb(urb);
        else usb_kill_urb(urb);
        if (!atomic_read(&urb->use_count) && urb->anchor == anchor) usb_unanchor_urb(urb);
        usb_free_urb(urb);
    }
}

void usb_kill_anchored_urbs(struct usb_anchor *anchor) { drain_anchor(anchor, false); }
EXPORT_SYMBOL_GPL(usb_kill_anchored_urbs);
void usb_poison_anchored_urbs(struct usb_anchor *anchor) { drain_anchor(anchor, true); }
EXPORT_SYMBOL_GPL(usb_poison_anchored_urbs);

void usb_unpoison_anchored_urbs(struct usb_anchor *anchor)
{
    unsigned long flags;
    spin_lock_irqsave(&anchor->lock, flags);
    if (anchor->poisoned) {
        struct urb *urb;
        list_for_each_entry(urb, &anchor->urb_list, anchor_list)
            usb_unpoison_urb(urb);
        anchor->poisoned = 0;
    }
    spin_unlock_irqrestore(&anchor->lock, flags);
}
EXPORT_SYMBOL_GPL(usb_unpoison_anchored_urbs);
