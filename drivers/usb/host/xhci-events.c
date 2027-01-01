/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"

struct xhci_command {
    struct list_head cmd_list;
    struct xhci_pending pending;
    u8 slot_id, status;
};

/** @brief Consume only events whose cycle bit has been transferred to software.
 * @param xhci Controller that owns the event ring and its MMIO registers.
 * Completion callbacks are deferred until the event lock has been released.
 * Port events stay latched in PORTSC until the hub acknowledges each change.
 * Leave the ring untouched after a controller fault until startup clears it.
 */
void xhci_events(struct xhci_hcd *xhci)
{
    unsigned long flags;
    spin_lock_irqsave(&xhci->lock, flags);
    if (__atomic_load_n(&xhci->stop.failed, __ATOMIC_ACQUIRE))
        goto unlock;

    /* A failed controller need not produce a Host Controller Event. An
     * inaccessible PCI device also reports all ones in USBSTS. */
    if (xhci_read(xhci, xhci->operational + XHCI_STATUS) & XHCI_STATUS_FATAL) {
        __atomic_store_n(&xhci->stop.failed, true, __ATOMIC_RELEASE);
        goto unlock;
    }
    volatile struct xhci_trb *ring = xhci->events.cpu;
    unsigned int count = 0;
    while (ring && count < XHCI_EVENT_COUNT) {
        volatile struct xhci_trb *entry = ring + xhci->event_index;
        u32 control = entry->control;
        if ((control & XHCI_TRB_CYCLE) != xhci->event_cycle) break;
        dma_rmb();
        struct xhci_trb event = {entry->lo, entry->hi, entry->status, control};
        ++count;
        if (++xhci->event_index == XHCI_EVENT_COUNT) {
            xhci->event_index = 0;
            xhci->event_cycle ^= 1;
        }
        switch ((control >> 10) & 63) {
        case XHCI_EVENT_COMMAND: {
            struct xhci_command *cmd = list_first_entry_or_null(&xhci->cmd_list,
                                                                struct xhci_command, cmd_list);
            if (!cmd || !xhci_event_match(&cmd->pending, &event)) break;
            xhci_ring_reclaim(&xhci->command_ring, 1, false);
            list_del_init(&cmd->cmd_list);
            cmd->slot_id = control >> 24;
            __atomic_store_n(&cmd->status, event.status >> 24, __ATOMIC_RELEASE);
            break;
        }
        case XHCI_EVENT_TRANSFER:
            xhci_handle_transfer(xhci, &event);
            break;
        case 37:
            __atomic_store_n(&xhci->stop.failed, true, __ATOMIC_RELEASE);
            break;
        }
    }
    if (count) {
        dma_wmb();
        xhci_write64(xhci, xhci->runtime + 0x38,
                     (xhci->events.physical + 16u * xhci->event_index) | BIT(3));
    }
unlock:
    spin_unlock_irqrestore(&xhci->lock, flags);
}

static int xhci_command_status(struct xhci_hcd *xhci, struct xhci_command *cmd)
{
    xhci_events(xhci);
    if (__atomic_load_n(&xhci->stop.failed, __ATOMIC_ACQUIRE)) return -ESHUTDOWN;
    return __atomic_load_n(&cmd->status, __ATOMIC_ACQUIRE);
}

/* Keep a separate completion for every submitted command. The command ring
 * runs in order, but independent HCDs may wait for different commands. */
int xhci_command(struct xhci_hcd *xhci, struct xhci_trb trb, u8 *slot)
{
    struct xhci_command cmd = {
        .pending = { .event_type = XHCI_EVENT_COMMAND, .slot = trb.control >> 24 },
    };
    unsigned long flags;
    int status, rc;
    spin_lock_irqsave(&xhci->lock, flags);
    if (__atomic_load_n(&xhci->stop.failed, __ATOMIC_ACQUIRE)) rc = -ESHUTDOWN;
    else rc = xhci_ring_submit(&xhci->command_ring, &trb, 1, &cmd.pending);
    if (!rc) {
        list_add_tail(&cmd.cmd_list, &xhci->cmd_list);
        dma_wmb();
        xhci_write(xhci, xhci->doorbells, 0);
    }
    spin_unlock_irqrestore(&xhci->lock, flags);
    if (rc) return rc;
    rc = read_poll_timeout_atomic(xhci_command_status, status, status != 0, 2,
                                  5000000, false, xhci, &cmd);
    if (rc || status < 0) {
        spin_lock_irqsave(&xhci->lock, flags);
        if (!list_empty(&cmd.cmd_list)) {
            list_del_init(&cmd.cmd_list);
            xhci_ring_quarantine(&xhci->command_ring);
            __atomic_store_n(&xhci->stop.failed, true, __ATOMIC_RELEASE);
        } else status = cmd.status;
        spin_unlock_irqrestore(&xhci->lock, flags);
        if (status <= 0) return rc ? rc : status;
    }
    if (slot) *slot = cmd.slot_id;
    if (status == 1) return 0;
    pr_warn("[usb] xHCI %s command=%u slot=%u completion=%d\n",
            pci_name(xhci->pdev), (trb.control >> 10) & 63, trb.control >> 24, status);
    switch (status) {
    case 4: return -EPROTO;
    case 7: return -ENOMEM;
    case 8:
    case 9: return -ENOSPC;
    case 11: return -ENODEV;
    case 17:
    case 19: return -EINVAL;
    default: return -EIO;
    }
}
