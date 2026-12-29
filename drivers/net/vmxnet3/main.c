/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../ethernet.h"
#include <linux/dma-mapping.h>
#include <reliefnt/net_device.h>

static const struct reliefos_driver_kernel_api *kernel_api;
static struct vmx_device *retained;
static unsigned int bound;
static bool registered;
static int probe_error, stop_error;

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
    if (done < budget) napi_complete_done(napi, done);
    return done;
}

static const struct net_device_ops netdev_ops = {
    .ndo_open = ethernet_open, .ndo_stop = ethernet_stop, .ndo_start_xmit = vmx_xmit,
};
static const struct ethtool_ops ethtool_ops = { .get_link = get_link };

static int stop_device(struct vmx_device *d)
{
    int rc = vmx_hardware_stop(d);
    if (rc)
        return rc;
    vmx_free(d);
    for (unsigned i = 0; i < 2; ++i)
        if (d->bar[i])
            d->api->unmap_mmio(d->bar[i], VMX_BAR_BYTES);
    if (d->command_saved) {
        const struct reliefos_driver_pci_device *p = &d->pci;
        d->api->pci_write16(p->bus, p->slot, p->function, 4, d->original_command);
    }
    return 0;
}

/** @brief Revoke packet callbacks first. A controller that still owns DMA
 * keeps its net_device allocation and PCI reference until a successful retry.
 */
static void release_device(struct vmx_device *d)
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

static int vmx_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    const struct reliefos_driver_kernel_api *api = kernel_api;
    struct reliefos_driver_pci_device pci = ethernet_pci_identity(pdev);
    int rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (rc) rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (rc) goto failed;
    struct net_device *dev = alloc_etherdev(sizeof(struct vmx_device));
    rc = -ENOMEM;
    if (!dev) goto failed;
    struct vmx_device *d = netdev_priv(dev);
    d->api = api;
    d->pci = pci;
    d->pdev = pci_dev_get(pdev);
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
    ++bound;
    d->ifindex = dev->ifindex;
    __atomic_store_n(&d->active, true, __ATOMIC_RELEASE);
    if (d->irq_handle) netdev_rx_notify(d->ifindex);
    api->console_log(CONSOLE_LOG_INFO,
                     "[vmxnet3] %02x:%02x.%u MAC=%02x:%02x:%02x:%02x:%02x:%02x link=%s irq=%s\n",
                     pci.bus, pci.slot, pci.function, d->mac[0], d->mac[1], d->mac[2],
                     d->mac[3], d->mac[4], d->mac[5], get_link(dev) ? "up" : "down",
                     d->irq_mode==1 ? "msix" : d->irq_mode==2 ? "msi" : "poll");
    return 0;
failed:
    api->console_log(CONSOLE_LOG_WARN, "[vmxnet3] %02x:%02x.%u initialization failed (%d)\n",
                     pci.bus, pci.slot, pci.function, rc);
    if (!probe_error) probe_error = rc;
    return rc;
}

static void vmx_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    --bound;
    release_device(netdev_priv(dev));
}

static struct pci_driver vmxnet3_driver = {
    .name = "vmxnet3", .id_table = vmxnet3_ids, .probe = vmx_probe, .remove = vmx_remove,
};

static int start(const struct reliefos_driver_kernel_api *api)
{
    if (!api || api->abi_version != RELIEFOS_DRIVER_ABI_VERSION ||
        api->struct_size < RELIEFOS_DRIVER_PHYS_MAP_API_SIZE ||
        !api->pci_read16 || !api->pci_write16 || !api->pci_read32 || !api->map_mmio ||
        !api->unmap_mmio || !api->console_log || !api->report_teardown_failure)
        return -EINVAL;
    if (registered || retained) return -EBUSY;
    kernel_api = api;
    probe_error = stop_error = 0;
    int ret = pci_register_driver(&vmxnet3_driver);
    if (ret) return ret;
    if (!bound || stop_error) {
        pci_unregister_driver(&vmxnet3_driver);
        return stop_error ? stop_error : probe_error ? probe_error : -ENODEV;
    }
    registered = true;
    return 0;
}

static void stop(void)
{
    struct vmx_device *retry = retained;
    retained = NULL;
    stop_error = 0;
    while (retry) {
        struct vmx_device *d = retry;
        retry = d->next;
        release_device(d);
    }
    if (registered) {
        pci_unregister_driver(&vmxnet3_driver);
        registered = false;
    }
    if (stop_error) kernel_api->report_teardown_failure(stop_error);
    else kernel_api = NULL;
}

const struct reliefos_driver_module vmxnet3_driver_module = {
    .magic = RELIEFOS_DRIVER_MODULE_MAGIC,
    .abi_version = RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size = sizeof(struct reliefos_driver_module),
    .kind = RELIEFOS_DRIVER_KIND_NETWORK,
    .name = "vmxnet3",
    .version = 2,
    .init = start,
    .fini = stop,
};
