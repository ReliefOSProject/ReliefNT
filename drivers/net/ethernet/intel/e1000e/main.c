/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../../../ethernet.h"
#include <linux/dma-mapping.h>

static const struct pci_device_id e1000e_ids[] = {
    { PCI_DEVICE(0x8086, 0x10d3), .class = 0x020000, .class_mask = 0xffff00 },
    { PCI_DEVICE(0x8086, 0x150c), .class = 0x020000, .class_mask = 0xffff00 },
    { }
};
MODULE_DEVICE_TABLE(pci, e1000e_ids);

static u32 get_link(struct net_device *dev)
{
    struct e1k_device *d = netdev_priv(dev);
    if (!d->active) return 0;
    uint64_t flags;
    spin_lock_irqsave(&d->carrier_lock,flags);
    uint64_t now=get_jiffies_64();
    if (!d->carrier_valid || d->carrier_tick!=now) {
        d->carrier_up=(e1k_read(d,E1K_STATUS)&E1K_STATUS_LINK)!=0;
        d->carrier_tick=now;
        d->carrier_valid=true;
    }
    bool up=d->carrier_up;
    spin_unlock_irqrestore(&d->carrier_lock,flags);
    return up;
}

static netdev_tx_t e1k_xmit(struct sk_buff *skb, struct net_device *dev)
{
    int rc = skb_linearize(skb);
    if (!rc) rc = e1k_send(netdev_priv(dev), skb->data, skb->len);
    return ethernet_tx_complete(dev, skb, rc);
}

static int e1k_poll(struct napi_struct *napi, int budget)
{
    struct e1k_device *d = netdev_priv(napi->dev);
    int done = 0;
    while (done < budget) {
        struct sk_buff *skb = ethernet_rx_buffer(napi, E1K_BUFFER);
        if (!skb) break;
        uint32_t length = 0;
        int result = e1k_receive(d, skb->data, E1K_BUFFER, &length);
        if (!result) break;
        ethernet_rx_complete(napi, result, length);
        ++done;
        if (result < 0) break;
    }
    if (done < budget && napi_complete_done(napi, done))
        e1k_interrupt_complete(d);
    return done;
}

static int e1k_open(struct net_device *dev)
{
    struct e1k_device *d = netdev_priv(dev);
    napi_enable(&d->napi);
    netif_start_queue(dev);
    if (d->irq_handle) napi_schedule(&d->napi);
    return 0;
}

static int e1k_close(struct net_device *dev)
{
    struct e1k_device *d = netdev_priv(dev);
    netif_stop_queue(dev);
    napi_disable(&d->napi);
    return 0;
}

static const struct net_device_ops netdev_ops = {
    .ndo_open = e1k_open, .ndo_stop = e1k_close, .ndo_start_xmit = e1k_xmit,
};
static const struct ethtool_ops ethtool_ops = { .get_link = get_link };

static void stop_device(struct e1k_device *d)
{
    e1k_interrupt_stop(d);
    if (e1k_hardware_stop(d))
        pr_warn("%s controller stop failed\n", pci_name(d->pdev));
    if (!d->command_saved || net_dma_stopped(d->pdev))
        e1k_free_rings(d);
    if (d->registers) pci_iounmap(d->pdev, (void *)d->registers);
    if (d->regions_requested) pci_release_regions(d->pdev);
    if (d->command_saved)
        pci_write_config_word(d->pdev, PCI_COMMAND, d->original_command & ~PCI_COMMAND_MASTER);
}

static void release_device(struct e1k_device *d)
{
    unregister_netdev(d->netdev);
    stop_device(d);
    netif_napi_del(&d->napi);
    free_netdev(d->netdev);
}

static int e1k_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (rc) rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (rc) goto failed;
    struct net_device *dev = alloc_etherdev(sizeof(struct e1k_device));
    rc = -ENOMEM;
    if (!dev) goto failed;
    struct e1k_device *d = netdev_priv(dev);
    d->pdev = pdev;
    d->netdev = dev;
    SET_NETDEV_DEV(dev, &pdev->dev);
    dev->netdev_ops = &netdev_ops;
    dev->ethtool_ops = &ethtool_ops;
    netif_napi_add(dev, &d->napi, e1k_poll);
    rc = e1k_hardware_start(d);
    if (!rc) rc = e1k_allocate_rings(d);
    if (!rc) {
        pci_set_master(pdev);
        if (!pdev->is_busmaster) rc = -EIO;
    }
    if (!rc) {
        e1k_enable_rings(d);
        d->active = true;
    }
    if (!rc) {
        eth_hw_addr_set(dev, d->mac);
        rc = register_netdev(dev);
    }
    if (rc) {
        release_device(d);
        goto failed;
    }
    pci_set_drvdata(pdev, dev);
    e1k_write(d, E1K_CTRL_EXT, e1k_read(d, E1K_CTRL_EXT) | E1K_DRV_LOAD);
    e1k_flush(d);
    e1k_interrupt_start(d, dev->ifindex);
    pr_info(
        "[e1000e] %02x:%02x.%u Intel %04x:%04x MAC=%02x:%02x:%02x:%02x:%02x:%02x; link=%s irq=%s\n",
        pdev->bus->number,PCI_SLOT(pdev->devfn),PCI_FUNC(pdev->devfn),pdev->vendor,pdev->device,
        d->mac[0],d->mac[1],d->mac[2],d->mac[3],d->mac[4],d->mac[5],
        get_link(dev)?"up":"negotiating/down", d->irq_handle?"msi":"poll");
    return 0;
failed:
    pr_warn("[e1000e] %02x:%02x.%u initialization failed (%d)\n",
                     pdev->bus->number, PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn), rc);
    return rc;
}

static void e1k_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    release_device(netdev_priv(dev));
}

static struct pci_driver e1000e_driver = {
    .name = "e1000e", .id_table = e1000e_ids, .probe = e1k_probe, .remove = e1k_remove,
};
module_pci_driver(e1000e_driver);

MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT Intel 82574/82583 PCIe Gigabit Ethernet driver");
