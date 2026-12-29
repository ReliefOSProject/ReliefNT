/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../ethernet.h"
#include <linux/dma-mapping.h>
#include <reliefnt/net_device.h>

static const struct reliefos_driver_kernel_api *kernel_api;
static struct e1k_device *retained;
static unsigned int bound;
static bool registered;
static int probe_error, stop_error;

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
    if (!d->api->ticks) return (e1k_read(d,E1K_STATUS)&E1K_STATUS_LINK)!=0;
    uint64_t flags;
    kernel_spin_lock_irqsave(&d->carrier_lock,&flags);
    uint64_t now=d->api->ticks();
    if (!d->carrier_valid || d->carrier_tick!=now) {
        d->carrier_up=(e1k_read(d,E1K_STATUS)&E1K_STATUS_LINK)!=0;
        d->carrier_tick=now;
        d->carrier_valid=true;
    }
    bool up=d->carrier_up;
    kernel_spin_unlock_irqrestore(&d->carrier_lock,flags);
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
    if (done < budget) napi_complete_done(napi, done);
    return done;
}

static const struct net_device_ops netdev_ops = {
    .ndo_open = ethernet_open, .ndo_stop = ethernet_stop, .ndo_start_xmit = e1k_xmit,
};
static const struct ethtool_ops ethtool_ops = { .get_link = get_link };

static int stop_device(struct e1k_device *d)
{
    e1k_interrupt_stop(d);
    int rc=e1k_hardware_stop(d);
    if (rc) return rc;
    e1k_free_rings(d);
    if (d->registers) d->api->unmap_mmio((void *)d->registers,E1K_MMIO_BYTES);
    if (d->command_saved) {
        const struct reliefos_driver_pci_device *p=&d->pci;
        d->api->pci_write16(p->bus,p->slot,p->function,4,d->original_command);
    }
    return 0;
}

/** @brief Revoke packet callbacks first. A controller that still owns DMA
 * keeps its net_device allocation and PCI reference until a successful retry.
 */
static void release_device(struct e1k_device *d)
{
    unregister_netdev(d->netdev);
    int rc = d->netdev->ifindex ? -EBUSY : stop_device(d);
    if (rc) {
        if (!stop_error) stop_error = rc;
        d->next = retained;
        retained = d;
        return;
    }
    netif_napi_del(&d->napi);
    pci_dev_put(d->pdev);
    free_netdev(d->netdev);
}

static int e1k_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    const struct reliefos_driver_kernel_api *api = kernel_api;
    struct reliefos_driver_pci_device pci = ethernet_pci_identity(pdev);
    int rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (rc) rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (rc) goto failed;
    struct net_device *dev = alloc_etherdev(sizeof(struct e1k_device));
    rc = -ENOMEM;
    if (!dev) goto failed;
    struct e1k_device *d = netdev_priv(dev);
    d->api = api;
    d->pci = pci;
    d->pdev = pci_dev_get(pdev);
    d->netdev = dev;
    SET_NETDEV_DEV(dev, &pdev->dev);
    dev->netdev_ops = &netdev_ops;
    dev->ethtool_ops = &ethtool_ops;
    netif_napi_add(dev, &d->napi, e1k_poll);
    rc = e1k_hardware_start(d);
    if (!rc) rc = e1k_allocate_rings(d);
    if (!rc) {
        uint16_t command = api->pci_read16(pci.bus, pci.slot, pci.function, 4);
        api->pci_write16(pci.bus, pci.slot, pci.function, 4, command | 6u);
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
    ++bound;
    e1k_write(d, E1K_CTRL_EXT, e1k_read(d, E1K_CTRL_EXT) | E1K_DRV_LOAD);
    e1k_flush(d);
    e1k_interrupt_start(d, dev->ifindex);
    api->console_log(CONSOLE_LOG_INFO,
        "[e1000e] %02x:%02x.%u Intel %04x:%04x MAC=%02x:%02x:%02x:%02x:%02x:%02x; link=%s irq=%s\n",
        pci.bus,pci.slot,pci.function,pci.vendor_id,pci.device_id,
        d->mac[0],d->mac[1],d->mac[2],d->mac[3],d->mac[4],d->mac[5],
        get_link(dev)?"up":"negotiating/down", d->irq_handle?"msi":"poll");
    return 0;
failed:
    api->console_log(CONSOLE_LOG_WARN, "[e1000e] %02x:%02x.%u initialization failed (%d)\n",
                     pci.bus, pci.slot, pci.function, rc);
    if (!probe_error) probe_error = rc;
    return rc;
}

static void e1k_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    --bound;
    release_device(netdev_priv(dev));
}

static struct pci_driver e1000e_driver = {
    .name = "e1000e", .id_table = e1000e_ids, .probe = e1k_probe, .remove = e1k_remove,
};

static int start(const struct reliefos_driver_kernel_api *api)
{
    if (!api || api->abi_version!=RELIEFOS_DRIVER_ABI_VERSION ||
        api->struct_size<RELIEFOS_DRIVER_PHYS_MAP_API_SIZE ||
        !api->pci_read16 || !api->pci_write16 || !api->pci_read32 ||
        !api->map_mmio || !api->unmap_mmio || !api->sleep_ms ||
        !api->console_log || !api->report_teardown_failure) return -EINVAL;
    if (registered || retained) return -EBUSY;
    kernel_api = api;
    probe_error = stop_error = 0;
    int ret = pci_register_driver(&e1000e_driver);
    if (ret) return ret;
    if (!bound || stop_error) {
        pci_unregister_driver(&e1000e_driver);
        return stop_error ? stop_error : probe_error ? probe_error : -ENODEV;
    }
    registered = true;
    return 0;
}

static void stop(void)
{
    struct e1k_device *retry = retained;
    retained = NULL;
    stop_error = 0;
    while (retry) {
        struct e1k_device *d = retry;
        retry = d->next;
        release_device(d);
    }
    if (registered) {
        pci_unregister_driver(&e1000e_driver);
        registered = false;
    }
    if (stop_error) kernel_api->report_teardown_failure(stop_error);
    else kernel_api = NULL;
}

const struct reliefos_driver_module e1000e_driver_module={
    .magic=RELIEFOS_DRIVER_MODULE_MAGIC,.abi_version=RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size=sizeof(struct reliefos_driver_module),.kind=RELIEFOS_DRIVER_KIND_NETWORK,
    .name="e1000e",.version=1,.init=start,.fini=stop,
};
