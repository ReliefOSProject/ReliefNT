/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/console.h>
#include <reliefnt/heap.h>
#include <reliefnt/rtl8153.h>
#include <reliefnt/time.h>

#define TX_TIMEOUT_TICKS (2u * RELIEFNT_TICK_HZ)
#define RECOVERY_TICKS (RELIEFNT_TICK_HZ / 4u)

struct ethernet_pipe {
    struct xhci_dma dma;
    unsigned dci;
    uint32_t offset;
    uint64_t submitted, failed_at;
    bool backing_off;
};

struct xhci_ethernet {
    struct rtl8153 *nic;
    struct ethernet_pipe rx, tx;
};

static uint32_t dma_offset(uint64_t address, uint32_t length)
{
    return (uint32_t)(0u - address) & (length - 1u);
}

static int pipe_allocate(struct xhci_device *device, struct ethernet_pipe *pipe,
                         uint8_t address, uint32_t length)
{
    pipe->dci = (address & 15u) * 2u + ((address & 0x80u) != 0);
    /* Reserve an aligned subrange so a single Normal TRB spans the aggregate
     * without crossing a 64 KiB boundary, irrespective of page allocator alignment. */
    uint32_t pages = length / 4096u;
    int rc = xhci_dma_alloc(device->controller, &pipe->dma, 2u * pages - 1u);
    if (!rc) pipe->offset = dma_offset(pipe->dma.physical, length);
    return rc;
}

static uint8_t *pipe_data(struct ethernet_pipe *pipe)
{
    return (uint8_t *)pipe->dma.cpu + pipe->offset;
}

int xhci_ethernet_attach(struct xhci_device *device, const struct usb_config_interface *interface)
{
    if (device->ethernet) return -EEXIST;
    struct xhci_ethernet *ethernet = kernel_malloc(sizeof(*ethernet));
    if (!ethernet) return -ENOMEM;
    *ethernet = (struct xhci_ethernet){0};
    int rc = pipe_allocate(device, &ethernet->rx, interface->in.address, RTL8153_RX_BYTES);
    if (!rc) rc = pipe_allocate(device, &ethernet->tx, interface->out.address, RTL8153_TX_BYTES);
    if (!rc) rc = rtl8153_attach(&device->usb, device->controller->host, xhci_delay, &ethernet->nic);
    if (rc) {
        xhci_dma_release(&ethernet->rx.dma);
        xhci_dma_release(&ethernet->tx.dma);
        kernel_free(ethernet);
        return rc;
    }
    struct xhci_controller *controller = device->controller;
    uint64_t flags;
    kernel_spin_lock_irqsave(&controller->event_lock, &flags);
    device->endpoints[ethernet->rx.dci].ethernet = true;
    device->endpoints[ethernet->tx.dci].ethernet = true;
    kernel_spin_unlock_irqrestore(&controller->event_lock, flags);
    device->ethernet = ethernet;
    usb_host_request_service(controller->host);
    return 0;
}

int xhci_ethernet_detach(struct xhci_device *device)
{
    return device->ethernet ? rtl8153_detach(device->ethernet->nic) : 0;
}

void xhci_ethernet_release(struct xhci_device *device)
{
    struct xhci_ethernet *ethernet = device->ethernet;
    if (!ethernet) return;
    rtl8153_release(ethernet->nic);
    xhci_dma_release(&ethernet->rx.dma);
    xhci_dma_release(&ethernet->tx.dma);
    kernel_free(ethernet);
    device->ethernet = NULL;
}

/** @brief Arm one Ethernet TD without waiting for a device that may NAK indefinitely. */
static int pipe_submit(struct xhci_device *device, struct ethernet_pipe *pipe,
                       uint32_t bytes, bool input, uint64_t now)
{
    struct xhci_controller *controller = device->controller;
    struct xhci_endpoint_state *endpoint = &device->endpoints[pipe->dci];
    struct xhci_trb trb;
    int rc = xhci_build_normal(pipe->dma.physical + pipe->offset, bytes, input, &trb);
    if (rc) return rc;
    uint64_t flags;
    kernel_spin_lock_irqsave(&controller->event_lock, &flags);
    if (!endpoint->configured || endpoint->active) rc = -EBUSY;
    else if (__atomic_load_n(&device->usb.disconnected, __ATOMIC_ACQUIRE) ||
             __atomic_load_n(&controller->stop.failed, __ATOMIC_ACQUIRE)) rc = -ENODEV;
    else {
        endpoint->completion = (struct xhci_completion){.pending={.length=bytes,
            .event_type=XHCI_EVENT_TRANSFER, .slot=device->slot_id, .endpoint=pipe->dci},
            .input=input};
        rc = xhci_ring_submit(&endpoint->ring, &trb, 1, &endpoint->completion.pending);
        if (!rc) {
            endpoint->active = true;
            pipe->submitted = now;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            xhci_write(controller, controller->doorbells + (uint32_t)device->slot_id * 4u, pipe->dci);
        }
    }
    kernel_spin_unlock_irqrestore(&controller->event_lock, flags);
    return rc;
}

/** @brief Reap one complete transfer and prove the ring reusable before returning. */
static int pipe_reap(struct xhci_device *device, struct ethernet_pipe *pipe,
                     bool input, uint64_t now, uint32_t *actual)
{
    struct xhci_controller *controller = device->controller;
    struct xhci_endpoint_state *endpoint = &device->endpoints[pipe->dci];
    uint64_t flags;
    kernel_spin_lock_irqsave(&controller->event_lock, &flags);
    if (!endpoint->active) {
        kernel_spin_unlock_irqrestore(&controller->event_lock, flags);
        return 0;
    }
    bool done = endpoint->completion.done;
    bool timed_out = !done && !input && now - pipe->submitted >= TX_TIMEOUT_TICKS;
    if (!done && !timed_out) {
        kernel_spin_unlock_irqrestore(&controller->event_lock, flags);
        return 0;
    }
    int rc = timed_out ? -ETIMEDOUT : endpoint->completion.result;
    bool halted = done && endpoint->completion.recovery;
    if (timed_out || halted) {
        if (halted) endpoint->needs_recovery = true;
        xhci_ring_quarantine(&endpoint->ring);
        kernel_spin_unlock_irqrestore(&controller->event_lock, flags);
        int recovered = xhci_endpoint_recover(device, pipe->dci, halted);
        return recovered ? recovered : rc;
    }
    *actual = endpoint->completion.actual;
    rc = xhci_ring_reclaim(&endpoint->ring, 1, false);
    if (!rc) endpoint->active = false;
    else {
        xhci_ring_quarantine(&endpoint->ring);
        __atomic_store_n(&controller->stop.failed, true, __ATOMIC_RELEASE);
    }
    kernel_spin_unlock_irqrestore(&controller->event_lock, flags);
    return rc ? rc : 1;
}

static void pipe_backoff(struct xhci_device *device, struct ethernet_pipe *pipe, uint64_t now, int rc)
{
    if (!pipe->backing_off && rc != -ENODEV)
        console_warn("[rtl8153] slot=%u endpoint=%u transfer error=%d\n",
                     device->slot_id, pipe->dci, rc);
    pipe->backing_off = true;
    pipe->failed_at = now;
}

/** @brief Advance the bulk rings in the waitable USB service under its transaction gate. */
void xhci_ethernet_service(struct xhci_device *device, uint64_t now)
{
    struct xhci_ethernet *ethernet = device->ethernet;
    if (!ethernet || __atomic_load_n(&device->usb.disconnected, __ATOMIC_ACQUIRE)) return;
    bool carrier = rtl8153_link_poll(ethernet->nic, now);
    for (unsigned direction = 0; direction < 2; ++direction) {
        bool input = direction == 0;
        struct ethernet_pipe *pipe = input ? &ethernet->rx : &ethernet->tx;
        if (__atomic_load_n(&device->controller->stop.failed, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&device->usb.disconnected, __ATOMIC_ACQUIRE))
            break;
        uint32_t actual = 0;
        int rc = pipe_reap(device, pipe, input, now, &actual);
        if (rc < 0) {
            pipe_backoff(device, pipe, now, rc);
            continue;
        }
        if (rc > 0 && input && actual)
            rtl8153_receive(ethernet->nic, pipe_data(pipe), actual);
        if (!carrier || device->endpoints[pipe->dci].active ||
            (pipe->backing_off && now - pipe->failed_at < RECOVERY_TICKS))
            continue;
        uint32_t bytes = input ? RTL8153_RX_BYTES :
            rtl8153_transmit(ethernet->nic, pipe_data(pipe), RTL8153_TX_BYTES);
        if (!bytes) continue;
        int submit = pipe_submit(device, pipe, bytes, input, now);
        if (submit) pipe_backoff(device, pipe, now, submit);
        else pipe->backing_off = false;
    }
}
