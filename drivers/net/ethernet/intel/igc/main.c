/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../../../ethernet.h"
#include <linux/dma-mapping.h>

static const struct pci_device_id i225_ids[] = {
    { PCI_DEVICE(0x8086, 0x15f3), .class = 0x020000, .class_mask = 0xffff00 },
    { PCI_DEVICE(0x8086, 0x125c), .class = 0x020000, .class_mask = 0xffff00 },
    { }
};
MODULE_DEVICE_TABLE(pci, i225_ids);

static const char *device_model(const struct pci_dev *pci)
{
    if (pci->vendor != 0x8086 || pci->class >> 8 != 0x0200 ||
        (pci->hdr_type & 0x7f) != 0)
        return NULL;

    switch (pci->device) {
    case I225_V_DEVICE_ID:
        return "Intel I225-V";
    case I226_V_DEVICE_ID:
        return "Intel I226-V";
    default:
        return NULL;
    }
}

static u32 get_link(struct net_device *dev)
{
    struct i225_device *d = netdev_priv(dev);
    return d->active && (i225_read(d, I225_STATUS) & I225_STATUS_LINK);
}

static netdev_tx_t i225_xmit(struct sk_buff *skb, struct net_device *dev)
{
    int rc = skb_linearize(skb);
    if (!rc) rc = i225_send(netdev_priv(dev), skb->data, skb->len);
    return ethernet_tx_complete(dev, skb, rc);
}

static int i225_poll(struct napi_struct *napi, int budget)
{
    struct i225_device *d = netdev_priv(napi->dev);
    int done = 0;
    while (done < budget) {
        struct sk_buff *skb = ethernet_rx_buffer(napi, I225_BUFFER_BYTES);
        if (!skb) break;
        uint32_t length = 0;
        int result = i225_receive(d, skb->data, I225_BUFFER_BYTES, &length);
        if (!result) break;
        ethernet_rx_complete(napi, result, length);
        ++done;
        if (result < 0) break;
    }
    if (done < budget && napi_complete_done(napi, done))
        i225_interrupt_complete(d);
    return done;
}

static int i225_open(struct net_device *dev)
{
    struct i225_device *d = netdev_priv(dev);
    napi_enable(&d->napi);
    netif_start_queue(dev);
    if (d->irq_handle) napi_schedule(&d->napi);
    return 0;
}

static int i225_close(struct net_device *dev)
{
    struct i225_device *d = netdev_priv(dev);
    netif_stop_queue(dev);
    napi_disable(&d->napi);
    return 0;
}

static const struct net_device_ops netdev_ops = {
    .ndo_open = i225_open, .ndo_stop = i225_close, .ndo_start_xmit = i225_xmit,
};
static const struct ethtool_ops ethtool_ops = { .get_link = get_link };

static void stop_device(struct i225_device *d)
{
    i225_interrupt_stop(d);
    if (i225_hardware_stop(d))
        pr_warn("%s controller stop failed\n", pci_name(d->pdev));
    if (!d->command_saved || net_dma_stopped(d->pdev))
        i225_free_rings(d);
    if (d->registers)
        pci_iounmap(d->pdev, (void *)d->registers);
    if (d->regions_requested) pci_release_regions(d->pdev);
    if (d->command_saved)
        pci_write_config_word(d->pdev, PCI_COMMAND, d->original_command & ~PCI_COMMAND_MASTER);
}

static void release_device(struct i225_device *d)
{
    unregister_netdev(d->netdev);
    stop_device(d);
    netif_napi_del(&d->napi);
    free_netdev(d->netdev);
}

static int i225_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    const char *model = device_model(pdev);
    if (!model) return -ENODEV;
    int rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (rc) rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (rc) goto failed;
    struct net_device *dev = alloc_etherdev(sizeof(struct i225_device));
    rc = -ENOMEM;
    if (!dev) goto failed;
    struct i225_device *d = netdev_priv(dev);
    d->pdev = pdev;
    d->netdev = dev;
    SET_NETDEV_DEV(dev, &pdev->dev);
    dev->netdev_ops = &netdev_ops;
    dev->ethtool_ops = &ethtool_ops;
    netif_napi_add(dev, &d->napi, i225_poll);
    rc = i225_hardware_start(d);
    if (!rc) i225_interrupt_prepare(d);
    if (!rc) rc = i225_allocate_rings(d);
    if (!rc) rc = i225_configure_rings(d);
    if (!rc) rc = i225_activate_busmaster(d);
    if (!rc) {
        i225_enable_rings(d);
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
    i225_interrupt_start(d, dev->ifindex);
    pr_info(
        "[i225] %02x:%02x.%u %s MAC=%02x:%02x:%02x:%02x:%02x:%02x; link=%s irq=%s\n",
        pdev->bus->number, PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn), model, d->mac[0], d->mac[1], d->mac[2],
        d->mac[3], d->mac[4], d->mac[5], get_link(dev) ? "up" : "down",
        d->irq_handle ? "msi" : "poll");
    return 0;
failed:
    pr_warn("[i225] %02x:%02x.%u initialization failed (%d)\n",
                     pdev->bus->number, PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn), rc);
    return rc;
}

static void i225_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    release_device(netdev_priv(dev));
}

static struct pci_driver i225_driver = {
    .name = "igc", .id_table = i225_ids, .probe = i225_probe, .remove = i225_remove,
};
module_pci_driver(i225_driver);

MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT Intel I225-V and I226-V 2.5GbE network driver");
