/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/* Only controllers whose stop failed need storage beyond PCI unbind. */
static struct r8139_device *retained;
static const struct reliefos_driver_kernel_api *services;
static unsigned int bound;
static int first_error, stop_error;
static bool registered;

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
            if (rc < 0) {
                ++dev->stats.rx_errors;
                napi->poll_error = rc;
            }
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

/** @brief Revoke networking and prove STOP before releasing coherent mappings.
 * @param d Retained controller. @return Zero on release or a retryable errno.
 */
static int release_device(struct r8139_device *d)
{
    unregister_netdev(d->netdev);
    if (d->netdev->ifindex) return -EBUSY;
    netif_napi_del(&d->napi);
    int rc = r8139_stop(d);
    if (rc) return rc;
    r8139_free(d);
    if (d->command_saved)
        pci_write_config_word(d->pdev, PCI_COMMAND, d->original_command & ~PCI_COMMAND_MASTER);
    pci_dev_put(d->pdev);
    free_netdev(d->netdev);
    return 0;
}

/** @brief Quarantine a failed STOP with the PCI function and buffers pinned. */
static void retire_device(struct r8139_device *d)
{
    int ret = release_device(d);
    if (!ret) return;
    d->next = retained;
    retained = d;
    if (!stop_error) stop_error = ret;
}

static int rtl8139_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int ret = -ENOMEM;
    struct net_device *dev = alloc_etherdev(sizeof(struct r8139_device));
    if (!dev) goto fail;
    struct r8139_device *d = netdev_priv(dev);
    *d = (struct r8139_device){.api = services, .pdev = pci_dev_get(pdev), .netdev = dev};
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
    ++bound;
    services->console_log(CONSOLE_LOG_INFO,
        "[rtl8139] %s io=%04x MAC=%02x:%02x:%02x:%02x:%02x:%02x link=%s irq=poll\n",
        pci_name(pdev), d->io_base, d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4],
        d->mac[5], rtl8139_get_link(dev) ? "up" : "down");
    return 0;
fail:
    if (!first_error) first_error = ret;
    services->console_log(CONSOLE_LOG_WARN, "[rtl8139] %s probe failed: %d\n", pci_name(pdev), ret);
    return ret;
}

static void rtl8139_remove(struct pci_dev *pdev)
{
    struct net_device *dev = pci_get_drvdata(pdev);
    if (!dev) return;
    pci_set_drvdata(pdev, NULL);
    --bound;
    retire_device(netdev_priv(dev));
}

static struct pci_driver rtl8139_driver = {
    .name = "rtl8139", .id_table = rtl8139_ids,
    .probe = rtl8139_probe, .remove = rtl8139_remove,
};

/* Keep manager admission for service publication and retryable module STOP.
 * PCI owns matching, independent per-function binding and normal teardown. */
static int start(const struct reliefos_driver_kernel_api *api)
{
    if (!api || api->abi_version != RELIEFOS_DRIVER_ABI_VERSION ||
        api->struct_size < RELIEFOS_DRIVER_LOG_API_SIZE || !api->sleep_ms ||
        !api->console_log || !api->report_teardown_failure)
        return -EINVAL;
    if (registered || retained) return -EBUSY;
    services = api;
    first_error = 0;
    int ret = pci_register_driver(&rtl8139_driver);
    if (ret) return ret;
    registered = true;
    if (bound && !retained) return 0;
    return first_error ? first_error : -ENODEV;
}

/** @brief Retry prior failures before unbinding newly stopped functions. */
static void stop(void)
{
    stop_error = 0;
    struct r8139_device *retry = retained;
    retained = NULL;
    while (retry) {
        struct r8139_device *next = retry->next;
        retire_device(retry);
        retry = next;
    }
    if (registered) {
        pci_unregister_driver(&rtl8139_driver);
        registered = false;
    }
    if (stop_error)
        services->report_teardown_failure(stop_error);
    else
        services = NULL;
}

const struct reliefos_driver_module rtl8139_driver_module = {
    .magic = RELIEFOS_DRIVER_MODULE_MAGIC,
    .abi_version = RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size = sizeof(struct reliefos_driver_module),
    .kind = RELIEFOS_DRIVER_KIND_NETWORK,
    .name = "rtl8139",
    .version = 1,
    .init = start,
    .fini = stop,
};
