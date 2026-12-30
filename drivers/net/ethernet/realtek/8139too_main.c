/* SPDX-License-Identifier: Apache-2.0 */
#include "8139too_internal.h"
#include "../../ethernet.h"

/* Only controllers whose stop failed need storage beyond PCI unbind. */

static const struct pci_device_id rtl8139_ids[] = {
    { PCI_DEVICE(0x10ec, 0x8139), .class = 0x020000, .class_mask = 0xffff00 },
    { }
};
MODULE_DEVICE_TABLE(pci, rtl8139_ids);

static u32 rtl8139_get_link(struct net_device *dev)
{
    struct r8139_device *d = netdev_priv(dev);
    unsigned long flags;
    spin_lock_irqsave(&d->lock, flags);
    bool ready = d->active && !d->fault && !(r8139_read8(d, R8139_MEDIA) & R8139_LINK_BAD);
    spin_unlock_irqrestore(&d->lock, flags);
    if (ready)
        netif_carrier_on(dev);
    else
        netif_carrier_off(dev);
    return ready;
}

static netdev_tx_t rtl8139_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
    int rc = skb_linearize(skb);
    if (!rc) rc = r8139_send(netdev_priv(dev), skb->data, skb->len);
    if (rc == -EAGAIN)
        return NETDEV_TX_BUSY;
    if (rc) {
        ++dev->stats.tx_errors;
        ++dev->stats.tx_dropped;
        dev_kfree_skb_any(skb);
    } else {
        ++dev->stats.tx_packets;
        dev->stats.tx_bytes += skb->len;
        dev_consume_skb_any(skb);
    }
    return NETDEV_TX_OK;
}

static int rtl8139_poll(struct napi_struct *napi, int budget)
{
    struct net_device *dev = napi->dev;
    struct r8139_device *d = netdev_priv(dev);
    int work = 0;
    while (work < budget) {
        struct sk_buff *skb;
        int rc = r8139_receive(d, &skb);
        if (rc <= 0) {
            if (rc < 0) ++dev->stats.rx_errors;
            break;
        }
        ++work;
        ++dev->stats.rx_packets;
        dev->stats.rx_bytes += skb->len;
        skb->protocol = eth_type_trans(skb, dev);
        netif_receive_skb(skb);
    }
    if (work < budget)
        napi_complete_done(napi, work);
    return work;
}

static int rtl8139_open(struct net_device *dev)
{
    struct r8139_device *d = netdev_priv(dev);
    napi_enable(&d->napi);
    netif_start_queue(dev);
    return 0;
}

static int rtl8139_close(struct net_device *dev)
{
    struct r8139_device *d = netdev_priv(dev);
    netif_stop_queue(dev);
    napi_disable(&d->napi);
    return 0;
}

static const struct net_device_ops rtl8139_ops = {
    .ndo_open = rtl8139_open,
    .ndo_stop = rtl8139_close,
    .ndo_start_xmit = rtl8139_start_xmit,
};
static const struct ethtool_ops rtl8139_ethtool_ops = {
    .get_link = rtl8139_get_link,
};

static int rtl8139_register_netdev(struct r8139_device *d)
{
    struct net_device *dev = d->netdev;
    SET_NETDEV_DEV(dev, &d->pdev->dev);
    dev->netdev_ops = &rtl8139_ops;
    dev->ethtool_ops = &rtl8139_ethtool_ops;
    eth_hw_addr_set(dev, d->mac);
    netif_napi_add(dev, &d->napi, rtl8139_poll);
    return register_netdev(dev);
}

static void retire_device(struct r8139_device *d)
{
    unregister_netdev(d->netdev);
    netif_napi_del(&d->napi);
    if (r8139_stop(d))
        pr_warn("[8139too] %s reset failed\n", pci_name(d->pdev));
    if (!d->command_saved || net_dma_stopped(d->pdev))
        r8139_free(d);
    if (d->command_saved)
        pci_write_config_word(d->pdev, PCI_COMMAND, d->original_command & ~PCI_COMMAND_MASTER);
    if (d->regions_requested) pci_release_region(d->pdev, 0);
    free_netdev(d->netdev);
}

static int rtl8139_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int ret = -ENOMEM;
    struct net_device *dev = alloc_etherdev(sizeof(struct r8139_device));
    if (!dev) goto fail;
    struct r8139_device *d = netdev_priv(dev);
    *d = (struct r8139_device){.pdev = pdev, .netdev = dev};
    ret = r8139_probe(d);
    if (!ret) ret = r8139_allocate(d);
    if (!ret) ret = r8139_activate(d);
    if (!ret) {
        d->active = true;
        ret = rtl8139_register_netdev(d);
    }
    if (ret) {
        retire_device(d);
        goto fail;
    }
    pci_set_drvdata(pdev, dev);
    pr_info(
        "[rtl8139] %s io=%04x MAC=%02x:%02x:%02x:%02x:%02x:%02x link=%s irq=poll\n",
        pci_name(pdev), d->io_base, d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4],
        d->mac[5], rtl8139_get_link(dev) ? "up" : "down");
    return 0;
fail:
    pr_warn("[rtl8139] %s probe failed: %d\n", pci_name(pdev), ret);
    return ret;
}

static void rtl8139_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    retire_device(netdev_priv(dev));
}

static struct pci_driver rtl8139_driver = {
    .name = "8139too", .id_table = rtl8139_ids,
    .probe = rtl8139_probe, .remove = rtl8139_remove,
};
module_pci_driver(rtl8139_driver);

MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT Realtek RTL8139 classic PCI Ethernet driver");
