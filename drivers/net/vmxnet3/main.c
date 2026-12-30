/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../ethernet.h"
#include <linux/dma-mapping.h>

static const struct pci_device_id vmxnet3_ids[] = {
    { PCI_DEVICE(0x15ad, 0x07b0), .class = 0x020000, .class_mask = 0xffff00 },
    { }
};
MODULE_DEVICE_TABLE(pci, vmxnet3_ids);

static u32 get_link(struct net_device *dev)
{
    return vmx_link(netdev_priv(dev));
}

static netdev_tx_t vmx_xmit(struct sk_buff *skb, struct net_device *dev)
{
    int rc = skb_linearize(skb);
    if (!rc) rc = vmx_send(netdev_priv(dev), skb->data, skb->len);
    return ethernet_tx_complete(dev, skb, rc);
}

static int vmx_poll(struct napi_struct *napi, int budget)
{
    struct vmx_device *d = netdev_priv(napi->dev);
    int done = 0;
    while (done < budget) {
        struct sk_buff *skb = ethernet_rx_buffer(napi, VMX_BUFFER_BYTES);
        if (!skb) break;
        uint32_t length = 0;
        int result = vmx_receive(d, skb->data, VMX_BUFFER_BYTES, &length);
        if (!result) break;
        ethernet_rx_complete(napi, result, length);
        ++done;
        if (result < 0) break;
    }
    if (done < budget && napi_complete_done(napi, done))
        vmx_interrupt_complete(d);
    return done;
}

static int vmx_open(struct net_device *dev)
{
    struct vmx_device *d = netdev_priv(dev);
    napi_enable(&d->napi);
    netif_start_queue(dev);
    if (d->irq_handle) napi_schedule(&d->napi);
    return 0;
}

static int vmx_close(struct net_device *dev)
{
    struct vmx_device *d = netdev_priv(dev);
    netif_stop_queue(dev);
    napi_disable(&d->napi);
    return 0;
}

static const struct net_device_ops netdev_ops = {
    .ndo_open = vmx_open, .ndo_stop = vmx_close, .ndo_start_xmit = vmx_xmit,
};
static const struct ethtool_ops ethtool_ops = { .get_link = get_link };

static void stop_device(struct vmx_device *d)
{
    if (vmx_hardware_stop(d))
        pr_warn("%s controller stop failed\n", pci_name(d->pdev));
    if (!d->command_saved || net_dma_stopped(d->pdev))
        vmx_free(d);
    for (unsigned i = 0; i < 2; ++i)
        if (d->bar[i])
            pci_iounmap(d->pdev, d->bar[i]);
    if (d->regions_requested) pci_release_regions(d->pdev);
    if (d->command_saved)
        pci_write_config_word(d->pdev, PCI_COMMAND, d->original_command & ~PCI_COMMAND_MASTER);
}

static void release_device(struct vmx_device *d)
{
    unregister_netdev(d->netdev);
    stop_device(d);
    netif_napi_del(&d->napi);
    free_netdev(d->netdev);
}

static int vmx_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (rc) rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (rc) goto failed;
    struct net_device *dev = alloc_etherdev(sizeof(struct vmx_device));
    rc = -ENOMEM;
    if (!dev) goto failed;
    struct vmx_device *d = netdev_priv(dev);
    d->pdev = pdev;
    d->netdev = dev;
    SET_NETDEV_DEV(dev, &pdev->dev);
    dev->netdev_ops = &netdev_ops;
    dev->ethtool_ops = &ethtool_ops;
    netif_napi_add(dev, &d->napi, vmx_poll);
    rc = vmx_hardware_start(d);
    if (!rc) vmx_interrupt_prepare(d);
    if (!rc) rc = vmx_allocate(d);
    if (!rc) rc = vmx_activate(d);
    if (!rc) {
        eth_hw_addr_set(dev, d->mac);
        rc = register_netdev(dev);
    }
    if (rc) {
        release_device(d);
        goto failed;
    }
    pci_set_drvdata(pdev, dev);
    d->ifindex = dev->ifindex;
    d->netdev->irq = d->irq_handle;
    __atomic_store_n(&d->active, true, __ATOMIC_RELEASE);
    if (d->irq_handle) napi_schedule(&d->napi);
    pr_info(
                     "[vmxnet3] %02x:%02x.%u MAC=%02x:%02x:%02x:%02x:%02x:%02x link=%s irq=%s\n",
                     pdev->bus->number, PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn), d->mac[0], d->mac[1], d->mac[2],
                     d->mac[3], d->mac[4], d->mac[5], get_link(dev) ? "up" : "down",
                     d->irq_mode==1 ? "msix" : d->irq_mode==2 ? "msi" : "poll");
    return 0;
failed:
    pr_warn("[vmxnet3] %02x:%02x.%u initialization failed (%d)\n",
                     pdev->bus->number, PCI_SLOT(pdev->devfn), PCI_FUNC(pdev->devfn), rc);
    return rc;
}

static void vmx_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    release_device(netdev_priv(dev));
}

static struct pci_driver vmxnet3_driver = {
    .name = "vmxnet3", .id_table = vmxnet3_ids, .probe = vmx_probe, .remove = vmx_remove,
};
module_pci_driver(vmxnet3_driver);

MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT VMware VMXNET3 Ethernet driver");
