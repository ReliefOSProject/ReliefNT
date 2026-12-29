/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRIVERS_NET_ETHERNET_H
#define RELIEFNT_DRIVERS_NET_ETHERNET_H
#include <linux/etherdevice.h>
#include <linux/pci.h>

/** @brief Try one masked PCI message source. Zero selects polling. */
static inline unsigned int ethernet_request_irq(struct pci_dev *pdev, unsigned int types,
                                                 irq_handler_t handler, void *data)
{
    if (pci_alloc_irq_vectors(pdev, 1, 1, types) < 0) return 0;
    int irq = pci_irq_vector(pdev, 0);
    if (irq > 0 && !request_irq(irq, handler, 0, pci_name(pdev), data))
        return irq;
    pci_free_irq_vectors(pdev);
    return 0;
}

static inline void ethernet_free_irq(struct pci_dev *pdev, unsigned int irq, void *data)
{
    if (!irq) return;
    free_irq(irq, data);
    pci_free_irq_vectors(pdev);
}

/* The remaining BAR and IRQ helpers still take a scalar PCI identity. */
static inline struct reliefos_driver_pci_device ethernet_pci_identity(const struct pci_dev *pdev)
{
    return (struct reliefos_driver_pci_device){
        .bus = pdev->bus->number, .slot = PCI_SLOT(pdev->devfn), .function = PCI_FUNC(pdev->devfn),
        .vendor_id = pdev->vendor, .device_id = pdev->device, .header_type = pdev->hdr_type,
        .class_code = pdev->class >> 16, .subclass = pdev->class >> 8, .prog_if = pdev->class,
    };
}

static inline int ethernet_open(struct net_device *dev)
{
    napi_enable(dev->napi);
    netif_start_queue(dev);
    return 0;
}

static inline int ethernet_stop(struct net_device *dev)
{
    netif_stop_queue(dev);
    napi_disable(dev->napi);
    return 0;
}

/* These rings copy outgoing data to coherent buffers before returning.
 * A full ring is the one path on which the caller keeps the skb. */
static inline netdev_tx_t ethernet_tx_complete(struct net_device *dev, struct sk_buff *skb,
                                               int result)
{
    if (result == -EAGAIN) return NETDEV_TX_BUSY;
    if (result) {
        dev->tx_error = result;
        ++dev->stats.tx_dropped;
        ++dev->stats.tx_errors;
        dev_kfree_skb_any(skb);
    } else {
        ++dev->stats.tx_packets;
        dev->stats.tx_bytes += skb->len;
        dev_consume_skb_any(skb);
    }
    return NETDEV_TX_OK;
}

/* Retain the unfilled skb across empty polls, including the IRQ-less path. */
static inline struct sk_buff *ethernet_rx_buffer(struct napi_struct *napi, unsigned int size)
{
    if (!napi->skb) napi->skb = napi_alloc_skb(napi, size);
    if (!napi->skb) napi->poll_error = -ENOMEM;
    return napi->skb;
}

static inline void ethernet_rx_complete(struct napi_struct *napi, int result, unsigned int length)
{
    struct net_device *dev = napi->dev;
    struct sk_buff *skb = napi->skb;
    if (result < 0 || length < ETH_HLEN || length > (unsigned int)skb_tailroom(skb)) {
        ++dev->stats.rx_errors;
        napi->poll_error = result < 0 ? result : -EBADMSG;
        return;
    }
    napi->skb = NULL;
    skb_put(skb, length);
    skb->protocol = eth_type_trans(skb, dev);
    ++dev->stats.rx_packets;
    dev->stats.rx_bytes += length;
    if (netif_receive_skb(skb) == NET_RX_DROP) ++dev->stats.rx_dropped;
}
#endif
