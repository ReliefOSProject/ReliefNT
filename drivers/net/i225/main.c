/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../ethernet.h"
#include <linux/dma-mapping.h>
#include <reliefnt/net_device.h>

static const struct reliefos_driver_kernel_api *kernel_api;
static struct i225_device *retained;
static unsigned int bound;
static bool registered;
static int probe_error, stop_error;

static const struct pci_device_id i225_ids[] = {
    { PCI_DEVICE(0x8086, 0x15f3), .class = 0x020000, .class_mask = 0xffff00 },
    { PCI_DEVICE(0x8086, 0x125c), .class = 0x020000, .class_mask = 0xffff00 },
    { }
};
MODULE_DEVICE_TABLE(pci, i225_ids);

static const char *device_model(const struct reliefos_driver_pci_device *pci)
{
    if (pci->vendor_id != 0x8086 || pci->class_code != 2 || pci->subclass != 0 ||
        (pci->header_type & 0x7f) != 0)
        return NULL;

    switch (pci->device_id) {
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
    if (done < budget) napi_complete_done(napi, done);
    return done;
}

static const struct net_device_ops netdev_ops = {
    .ndo_open = ethernet_open, .ndo_stop = ethernet_stop, .ndo_start_xmit = i225_xmit,
};
static const struct ethtool_ops ethtool_ops = { .get_link = get_link };

static int stop_device(struct i225_device *d)
{
    i225_interrupt_stop(d);
    int rc = i225_hardware_stop(d);
    if (rc)
        return rc;
    i225_free_rings(d);
    if (d->registers)
        d->api->unmap_mmio((void *)d->registers, I225_MMIO_BYTES);
    if (d->command_saved) {
        const struct reliefos_driver_pci_device *p = &d->pci;
        d->api->pci_write16(p->bus, p->slot, p->function, 4, d->original_command);
    }
    return 0;
}

/** @brief Revoke packet callbacks first. A controller that still owns DMA
 * keeps its net_device allocation and PCI reference until a successful retry.
 */
static void release_device(struct i225_device *d)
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

static int i225_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    const struct reliefos_driver_kernel_api *api = kernel_api;
    struct reliefos_driver_pci_device pci = ethernet_pci_identity(pdev);
    const char *model = device_model(&pci);
    if (!model) return -ENODEV;
    int rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (rc) rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (rc) goto failed;
    struct net_device *dev = alloc_etherdev(sizeof(struct i225_device));
    rc = -ENOMEM;
    if (!dev) goto failed;
    struct i225_device *d = netdev_priv(dev);
    d->api = api;
    d->pci = pci;
    d->pdev = pci_dev_get(pdev);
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
    ++bound;
    i225_interrupt_start(d, dev->ifindex);
    api->console_log(CONSOLE_LOG_INFO,
        "[i225] %02x:%02x.%u %s MAC=%02x:%02x:%02x:%02x:%02x:%02x; link=%s irq=%s\n",
        pci.bus, pci.slot, pci.function, model, d->mac[0], d->mac[1], d->mac[2],
        d->mac[3], d->mac[4], d->mac[5], get_link(dev) ? "up" : "down",
        d->irq_handle ? "msi" : "poll");
    return 0;
failed:
    api->console_log(CONSOLE_LOG_WARN, "[i225] %02x:%02x.%u initialization failed (%d)\n",
                     pci.bus, pci.slot, pci.function, rc);
    if (!probe_error) probe_error = rc;
    return rc;
}

static void i225_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    --bound;
    release_device(netdev_priv(dev));
}

static struct pci_driver i225_driver = {
    .name = "i225", .id_table = i225_ids, .probe = i225_probe, .remove = i225_remove,
};

static int start(const struct reliefos_driver_kernel_api *api)
{
    if (!api || api->abi_version != RELIEFOS_DRIVER_ABI_VERSION ||
        api->struct_size < RELIEFOS_DRIVER_PHYS_MAP_API_SIZE ||
        !api->pci_read16 || !api->pci_write16 || !api->pci_read32 ||
        !api->map_mmio || !api->unmap_mmio || !api->sleep_ms ||
        !api->console_log || !api->report_teardown_failure)
        return -EINVAL;
    if (registered || retained) return -EBUSY;
    kernel_api = api;
    probe_error = stop_error = 0;
    int ret = pci_register_driver(&i225_driver);
    if (ret) return ret;
    if (!bound || stop_error) {
        pci_unregister_driver(&i225_driver);
        return stop_error ? stop_error : probe_error ? probe_error : -ENODEV;
    }
    registered = true;
    return 0;
}

static void stop(void)
{
    struct i225_device *retry = retained;
    retained = NULL;
    stop_error = 0;
    while (retry) {
        struct i225_device *d = retry;
        retry = d->next;
        release_device(d);
    }
    if (registered) {
        pci_unregister_driver(&i225_driver);
        registered = false;
    }
    if (stop_error) kernel_api->report_teardown_failure(stop_error);
    else kernel_api = NULL;
}

const struct reliefos_driver_module i225_driver_module = {
    .magic=RELIEFOS_DRIVER_MODULE_MAGIC,.abi_version=RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size=sizeof(struct reliefos_driver_module),.kind=RELIEFOS_DRIVER_KIND_NETWORK,
    .name="i225",.version=1,.init=start,.fini=stop,
};
