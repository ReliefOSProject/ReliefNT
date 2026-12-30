/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRIVERS_NET_ETHERNET_H
#define RELIEFNT_DRIVERS_NET_ETHERNET_H
#include <linux/etherdevice.h>
#include <linux/pci.h>
#include <linux/printk.h>

/* Never return direct-mapped pages to the allocator while an unresponsive
 * function could still bus-master them. Failed devices cannot be rebound. */
static inline bool net_dma_stopped(struct pci_dev *pdev)
{
    u16 command;
    pci_clear_master(pdev);
    if (!pci_read_config_word(pdev, PCI_COMMAND, &command) &&
        !(command & PCI_COMMAND_MASTER) && pci_wait_for_pending_transaction(pdev))
        return true;
    __atomic_store_n(&pdev->error_state, pci_channel_io_perm_failure, __ATOMIC_RELEASE);
    pr_err("%s DMA still active, keeping coherent buffers reserved\n", pci_name(pdev));
    return false;
}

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

/* These rings copy outgoing data to coherent buffers before returning.
 * A full ring is the one path on which the caller keeps the skb. */
static inline netdev_tx_t ethernet_tx_complete(struct net_device *dev, struct sk_buff *skb,
                                               int result)
{
    if (result == -EAGAIN) return NETDEV_TX_BUSY;
    if (result) {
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
    if (!napi->skb) ++napi->dev->stats.rx_dropped;
    return napi->skb;
}

static inline void ethernet_rx_complete(struct napi_struct *napi, int result, unsigned int length)
{
    struct net_device *dev = napi->dev;
    struct sk_buff *skb = napi->skb;
    if (result < 0 || length < ETH_HLEN || length > (unsigned int)skb_tailroom(skb)) {
        ++dev->stats.rx_errors;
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
