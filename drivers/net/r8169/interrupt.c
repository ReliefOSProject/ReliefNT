/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/net_device.h>

#define RTL8168_IRQ_API_SIZE \
    (offsetof(struct reliefos_driver_kernel_api, free_pci_irq) + \
     sizeof(((struct reliefos_driver_kernel_api *)0)->free_pci_irq))

#define RTL8168_IRQ_SYSErr       0x8000u
#define RTL8168_IRQ_PCI_TIMEOUT  0x4000u
#define RTL8168_IRQ_SW           0x0100u
#define RTL8168_IRQ_TX_UNAVAIL   0x0080u
#define RTL8168_IRQ_RX_FIFO     0x0040u
#define RTL8168_IRQ_LINK         0x0020u
#define RTL8168_IRQ_RX_OVERFLOW  0x0010u
#define RTL8168_IRQ_TX_ERROR     0x0008u
#define RTL8168_IRQ_TX_OK        0x0004u
#define RTL8168_IRQ_RX_ERROR     0x0002u
#define RTL8168_IRQ_RX_OK        0x0001u
#define RTL8168_IRQ_MASK         (RTL8168_IRQ_TX_UNAVAIL | RTL8168_IRQ_RX_FIFO | \
                                  RTL8168_IRQ_LINK | RTL8168_IRQ_RX_OVERFLOW | \
                                  RTL8168_IRQ_TX_ERROR | RTL8168_IRQ_TX_OK | \
                                  RTL8168_IRQ_RX_ERROR | RTL8168_IRQ_RX_OK)

#define RTL8168_IMR 0x3cu
#define RTL8168_ISR 0x3eu

static void rtl8168_irq(void *context)
{
    struct rtl_device *d = context;
    uint32_t ifindex = 0;
    uint64_t flags;
    kernel_spin_lock_irqsave(&d->irq_lock, &flags);
    uint16_t status = rtl_read16(d, RTL8168_ISR);
    uint16_t enabled = rtl_read16(d, RTL8168_IMR);
    if (status & enabled) {
        rtl_write16(d, RTL8168_IMR, 0);
        rtl_write16(d, RTL8168_ISR, status);
        d->irq_masked = true;
        ifindex = d->irq_ifindex;
    }
    kernel_spin_unlock_irqrestore(&d->irq_lock, flags);
    if (ifindex)
        netdev_rx_notify(ifindex);
}

void rtl8168_interrupt_start(struct rtl_device *d, uint32_t ifindex)
{
    d->irq_masked = true;
    if (d->api->struct_size < RTL8168_IRQ_API_SIZE ||
        !d->api->request_pci_irq || !d->api->free_pci_irq)
        return;
    uint32_t handle = 0;
    if (d->api->request_pci_irq(&d->pci, rtl8168_irq, d, &handle))
        return;

    uint64_t flags;
    kernel_spin_lock_irqsave(&d->irq_lock, &flags);
    d->irq_handle = handle;
    d->irq_ifindex = ifindex;
    rtl_write16(d, RTL8168_IMR, 0);
    rtl_write16(d, RTL8168_ISR, UINT16_MAX);
    rtl_write16(d, 0xe2u, 0);
    rtl_write16(d, RTL8168_IMR, RTL8168_IRQ_MASK);
    d->irq_masked = false;
    kernel_spin_unlock_irqrestore(&d->irq_lock, flags);
    if (ifindex)
        netdev_rx_notify(ifindex);
}

void rtl8168_interrupt_complete(struct rtl_device *d)
{
    if (!d->irq_handle || !d->rx)
        return;
    uint32_t ifindex = 0;
    uint64_t flags;
    kernel_spin_lock_irqsave(&d->irq_lock, &flags);
    if (d->active && d->irq_masked) {
        rtl_write16(d, RTL8168_ISR, UINT16_MAX);
        rtl_write16(d, RTL8168_IMR, RTL8168_IRQ_MASK);
        d->irq_masked = false;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (d->rx[d->rx_next].command & RTL_DESC_OWN) {
            /* The ring is empty and the interrupt remains enabled. */
        } else {
            rtl_write16(d, RTL8168_IMR, 0);
            rtl_write16(d, RTL8168_ISR, UINT16_MAX);
            d->irq_masked = true;
            ifindex = d->irq_ifindex;
        }
    }
    kernel_spin_unlock_irqrestore(&d->irq_lock, flags);
    if (ifindex)
        netdev_rx_notify(ifindex);
}

void rtl8168_interrupt_stop(struct rtl_device *d)
{
    if (!d->irq_handle)
        return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&d->irq_lock, &flags);
    rtl_write16(d, RTL8168_IMR, 0);
    rtl_write16(d, RTL8168_ISR, UINT16_MAX);
    uint32_t handle = d->irq_handle;
    d->irq_handle = 0;
    d->irq_ifindex = 0;
    d->irq_masked = true;
    kernel_spin_unlock_irqrestore(&d->irq_lock, flags);
    d->api->free_pci_irq(handle);
}
