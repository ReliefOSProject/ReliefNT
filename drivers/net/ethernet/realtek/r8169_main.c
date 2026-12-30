/* SPDX-License-Identifier: Apache-2.0 */
#include "r8169_internal.h"
#include "../../ethernet.h"
#include <linux/dma-mapping.h>

static const struct pci_device_id r8169_ids[] = {
    { PCI_DEVICE(0x10ec, 0x8168), .class = 0x020000, .class_mask = 0xffff00 },
    { PCI_DEVICE(0x10ec, 0x8125), .class = 0x020000, .class_mask = 0xffff00 },
    { }
};
MODULE_DEVICE_TABLE(pci, r8169_ids);

static u32 get_link(struct net_device *dev)
{
    struct rtl_device *d = netdev_priv(dev);
    return d->active && (rtl_read8(d, 0x6c) & 2);
}

static netdev_tx_t rtl_xmit(struct sk_buff *skb, struct net_device *dev)
{
    int rc = skb_linearize(skb);
    if (!rc) rc = rtl_send(netdev_priv(dev), skb->data, skb->len);
    return ethernet_tx_complete(dev, skb, rc);
}

static int rtl_poll(struct napi_struct *napi, int budget)
{
    struct rtl_device *d = netdev_priv(napi->dev);
    int done = 0;
    while (done < budget) {
        struct sk_buff *skb = ethernet_rx_buffer(napi, RTL_BUFFER_SIZE);
        if (!skb) break;
        uint32_t length = 0;
        int result = rtl_receive(d, skb->data, RTL_BUFFER_SIZE, &length);
        if (!result) break;
        ethernet_rx_complete(napi, result, length);
        ++done;
        if (result < 0) break;
    }
    if (done < budget && napi_complete_done(napi, done))
        rtl8168_interrupt_complete(d);
    return done;
}

static int rtl_open(struct net_device *dev)
{
    struct rtl_device *d = netdev_priv(dev);
    napi_enable(&d->napi);
    netif_start_queue(dev);
    if (d->irq_handle) napi_schedule(&d->napi);
    return 0;
}

static int rtl_close(struct net_device *dev)
{
    struct rtl_device *d = netdev_priv(dev);
    netif_stop_queue(dev);
    napi_disable(&d->napi);
    return 0;
}

static const struct net_device_ops netdev_ops = {
    .ndo_open = rtl_open, .ndo_stop = rtl_close, .ndo_start_xmit = rtl_xmit,
};
static const struct ethtool_ops ethtool_ops = { .get_link = get_link };

static void stop_device(struct rtl_device *d)
{
    if (d->family == RTL_FAMILY_8168)
        rtl8168_interrupt_stop(d);
    if (rtl_hardware_stop(d))
        pr_warn("%s controller stop failed\n", pci_name(d->pdev));
    if (!d->command_saved || net_dma_stopped(d->pdev))
        rtl_free_rings(d);
    if (d->registers) pci_iounmap(d->pdev, (void *)d->registers);
    if (d->regions_requested) pci_release_regions(d->pdev);
    if (d->command_saved)
        pci_write_config_word(d->pdev, PCI_COMMAND, d->original_command & ~PCI_COMMAND_MASTER);
}

static void release_device(struct rtl_device *d)
{
    unregister_netdev(d->netdev);
    stop_device(d);
    netif_napi_del(&d->napi);
    free_netdev(d->netdev);
}

static int rtl_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (rc) rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (rc) goto failed;
    struct net_device *dev = alloc_etherdev(sizeof(struct rtl_device));
    rc = -ENOMEM;
    if (!dev) goto failed;
    struct rtl_device *d = netdev_priv(dev);
    d->pdev = pdev;
    d->netdev = dev;
    SET_NETDEV_DEV(dev, &pdev->dev);
    dev->netdev_ops = &netdev_ops;
    dev->ethtool_ops = &ethtool_ops;
    netif_napi_add(dev, &d->napi, rtl_poll);
    rc = rtl_hardware_probe(d);
    if (!rc) rc = rtl_hardware_stop(d);
    if (!rc) rc = rtl_allocate_rings(d);
    if (!rc) {
        pci_set_master(pdev);
        if (!pdev->is_busmaster) rc = -EIO;
    }
    if (!rc) rc = d->family == RTL_FAMILY_8125 ? rtl8125_start(d) : rtl8168_start(d);
    if (!rc) d->active = true;
    if (!rc) {
        eth_hw_addr_set(dev, d->mac);
        rc = register_netdev(dev);
    }
    if (rc) {
        release_device(d);
        goto failed;
    }
    pci_set_drvdata(pdev, dev);
    if (d->family == RTL_FAMILY_8168) rtl8168_interrupt_start(d, dev->ifindex);
    pr_info(
        "[r8169] %02x:%02x.%u %s %04x:%04x XID=%08x MAC=%02x:%02x:%02x:%02x:%02x:%02x; link=%s\n",
        pdev->bus->number,PCI_SLOT(pdev->devfn),PCI_FUNC(pdev->devfn),d->chip_name,pdev->vendor,pdev->device,d->xid,
        d->mac[0],d->mac[1],d->mac[2],d->mac[3],d->mac[4],d->mac[5],
        get_link(dev)?"up":"negotiating/down");
    return 0;
failed:
    pr_warn("[r8169] %02x:%02x.%u initialization failed (%d)\n",
                     pdev->bus->number, PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn), rc);
    return rc;
}

static void rtl_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    release_device(netdev_priv(dev));
}

static struct pci_driver r8169_driver = {
    .name = "r8169", .id_table = r8169_ids, .probe = rtl_probe, .remove = rtl_remove,
};
module_pci_driver(r8169_driver);

MODULE_LICENSE("Apache-2.0 AND ISC AND BSD-4-Clause AND LicenseRef-Realtek-Firmware AND LicenseRef-Realtek-r8169-Firmware");
MODULE_DESCRIPTION("ReliefNT Realtek RTL8111/8168 Gigabit and RTL8125 2.5GbE Ethernet");
