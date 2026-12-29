/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../ethernet.h"
#include <reliefnt/net_device.h>

/* Descriptor threshold, receive overrun and receive timer. */
#define E1K_RX_INTERRUPTS ((1u << 4) | (1u << 6) | (1u << 7))
#define E1K_ITR_64_US 250u

/** @brief Mask and acknowledge a receive event before queuing task-context work.
 * @param context Controller pinned by the MSI lease.
 */
static irqreturn_t e1k_rx_irq(int irq, void *context)
{
    (void)irq;
    struct e1k_device *d = context;
    uint64_t flags;
    kernel_spin_lock_irqsave(&d->irq_lock, &flags);
    e1k_write(d, E1K_IMC, E1K_RX_INTERRUPTS);
    (void)e1k_read(d, E1K_ICR);
    d->irq_masked = true;
    uint32_t id = d->irq_ifindex;
    kernel_spin_unlock_irqrestore(&d->irq_lock, flags);
    if (id) napi_schedule(&d->napi);
    return IRQ_HANDLED;
}

/** @copydoc e1k_interrupt_start */
void e1k_interrupt_start(struct e1k_device *d, uint32_t ifindex)
{
    d->irq_handle = ethernet_request_irq(d->pdev, PCI_IRQ_MSI, e1k_rx_irq, d);
    if (!d->irq_handle) return;

    uint64_t flags;
    kernel_spin_lock_irqsave(&d->irq_lock, &flags);
    d->irq_ifindex = ifindex;
    e1k_write(d, E1K_ITR, E1K_ITR_64_US);
    (void)e1k_read(d, E1K_ICR);
    e1k_write(d, E1K_IMS, E1K_RX_INTERRUPTS);
    e1k_flush(d);
    d->irq_masked = false;
    kernel_spin_unlock_irqrestore(&d->irq_lock, flags);
    netdev_rx_notify(ifindex);
}

/** @copydoc e1k_interrupt_complete */
void e1k_interrupt_complete(struct e1k_device *d)
{
    if (!d->irq_handle) return;
    uint64_t flags;
    uint32_t notify = 0;
    kernel_spin_lock_irqsave(&d->irq_lock, &flags);
    if (d->irq_masked && d->irq_ifindex) {
        e1k_write(d, E1K_IMS, E1K_RX_INTERRUPTS);
        e1k_flush(d);
        d->irq_masked = false;
        if (d->rx[d->rx_next].status & 1u) {
            e1k_write(d, E1K_IMC, E1K_RX_INTERRUPTS);
            (void)e1k_read(d, E1K_ICR);
            d->irq_masked = true;
            notify = d->irq_ifindex;
        }
    }
    kernel_spin_unlock_irqrestore(&d->irq_lock, flags);
    if (notify) netdev_rx_notify(notify);
}

/** @copydoc e1k_interrupt_stop */
void e1k_interrupt_stop(struct e1k_device *d)
{
    if (!d->irq_handle) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&d->irq_lock, &flags);
    e1k_write(d, E1K_IMC, E1K_RX_INTERRUPTS);
    (void)e1k_read(d, E1K_ICR);
    uint32_t handle = d->irq_handle;
    d->irq_handle = 0;
    d->irq_ifindex = 0;
    d->irq_masked = true;
    kernel_spin_unlock_irqrestore(&d->irq_lock, flags);
    ethernet_free_irq(d->pdev, handle, d);
}
