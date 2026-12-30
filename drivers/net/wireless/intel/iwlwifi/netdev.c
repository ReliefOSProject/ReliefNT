/* SPDX-License-Identifier: Apache-2.0 */
#include "platform.h"
#include "../../../ethernet.h"
#include "protocol.h"
#include <linux/jiffies.h>
#include <linux/errno.h>

/** @copydoc iwl9000_netdev_notify */
void iwl9000_netdev_notify(struct iwl9000_device *device)
{
    if (__atomic_load_n(&device->worker_live, __ATOMIC_ACQUIRE))
        schedule_delayed_work(&device->work, 0);
}

/** @brief Drain radio work outside IRQ/network callbacks with bounded reset retries.
 * @param work Retained owner-pinned station work.
 * Execution ownership is held once by the workqueue, and transport waits can
 * suspend it. A failed STOP retains every DMA lease. Three automatic reset
 * attempts are separated by one second. An administrative enable grants a
 * fresh bounded retry budget. Teardown closes requeue admission.
 */
static void netdev_work(struct work_struct *work)
{
    struct iwl9000_device *device = container_of(to_delayed_work(work), struct iwl9000_device, work);
    if (!__atomic_load_n(&device->worker_live, __ATOMIC_ACQUIRE)) return;
    struct wiphy *wiphy = device->wdev.wiphy;
    if (!mutex_trylock(&wiphy->mtx)) {
        schedule_delayed_work(&device->work, 1);
        return;
    }
    int rc = 0;
    unsigned long now = jiffies;
    bool requested = __atomic_exchange_n(&device->recovery_requested, false, __ATOMIC_ACQ_REL);
    if (requested && device->recovering && device->recovery_attempts >= 3) {
        device->recovery_attempts = 0;
        device->recovery_at = now;
    }
    if (device->recovering) {
        if (device->recovery_attempts >= 3) { wiphy_unlock(wiphy); return; }
        if (time_after_eq(now, device->recovery_at)) {
            ++device->recovery_attempts;
            rc = iwl9000_station_restart(&device->station, device->nvm_scratch,
                                           sizeof(device->nvm_scratch), device->aspm_l1);
            if (!rc) {
                device->recovering = false;
                device->recovery_attempts = 0;
                pr_info("[iwl9000] ifindex=%u reset complete\n", device->netdev->ifindex);
            }
        }
    } else rc = iwl9000_station_service(&device->station);
    if (rc) {
        iwl9000_platform_diagnose(device, rc);
        pr_warn(
            "[iwl9000] ifindex=%u phase=%u service=%d reset_attempt=%u\n",
            device->netdev->ifindex, device->radio.phase, rc, device->recovery_attempts);
        device->recovering = true;
        device->recovery_at = jiffies + HZ;
    }
    iwl9000_update_channels(device);
    wiphy_unlock(wiphy);
    unsigned long flags;
    spin_lock_irqsave(&device->station.lock, flags);
    bool output = device->station.rx_count;
    spin_unlock_irqrestore(&device->station.lock, flags);
    if (output) napi_schedule(&device->napi);
    if (!__atomic_load_n(&device->worker_live, __ATOMIC_ACQUIRE)) return;
    if (device->recovering && device->recovery_attempts >= 3) return;
    schedule_delayed_work(&device->work, device->recovering ? HZ : msecs_to_jiffies(10));
}

static int iwl9000_stop(struct net_device *dev)
{
    struct iwl9000_device *device = netdev_priv(dev);
    netif_stop_queue(dev);
    napi_disable(&device->napi);
    return 0;
}

static int iwl9000_open(struct net_device *dev)
{
    struct iwl9000_device *device = netdev_priv(dev);
    napi_enable(&device->napi);
    netif_start_queue(dev);
    __atomic_store_n(&device->recovery_requested, true, __ATOMIC_RELEASE);
    iwl9000_netdev_notify(device);
    return 0;
}

static u32 iwl9000_get_link(struct net_device *netdev)
{
    struct iwl9000_device *device = netdev_priv(netdev);
    iwl9000_netdev_notify(device);
    return iwl9000_station_ready(&device->station);
}

static const struct ethtool_ops iwl9000_ethtool_ops = { .get_link = iwl9000_get_link };

static netdev_tx_t iwl9000_xmit(struct sk_buff *skb, struct net_device *dev)
{
    int rc = skb_linearize(skb);
    struct iwl9000_device *device = netdev_priv(dev);
    if (!rc) rc = iwl9000_station_send(&device->station, skb->data, skb->len);
    if (!rc) iwl9000_netdev_notify(device);
    return ethernet_tx_complete(dev, skb, rc);
}

static int iwl9000_napi_poll(struct napi_struct *napi, int budget)
{
    int done = 0;
    while (done < budget) {
        struct sk_buff *skb = ethernet_rx_buffer(napi, IWL9000_ETHERNET_MAX);
        if (!skb) break;
        u32 length = 0;
        struct iwl9000_device *device = netdev_priv(napi->dev);
        int rc = iwl9000_station_receive(&device->station, skb->data,
                                   IWL9000_ETHERNET_MAX, &length);
        if (!rc) break;
        ethernet_rx_complete(napi, rc, length);
        ++done;
        if (rc < 0) break;
    }
    if (done < budget) napi_complete_done(napi, done);
    return done;
}

static const struct net_device_ops iwl9000_netdev_ops = {
    .ndo_open = iwl9000_open, .ndo_stop = iwl9000_stop, .ndo_start_xmit = iwl9000_xmit,
};

/** @copydoc iwl9000_netdev_open */
int iwl9000_netdev_open(struct iwl9000_device *device)
{
    if (device->netdev->ifindex || device->station.attached) return -EALREADY;
    __builtin_memcpy(device->mac, device->radio.nvm.mac, ETH_ALEN);
    device->station.netdev = device->netdev;
    int rc = iwl9000_station_initialize(&device->station, &device->radio,
                                         &device->transport, &device->firmware);
    if (rc) return rc;
    INIT_DELAYED_WORK(&device->work, netdev_work);
    rc = iwl9000_register_wiphy(device);
    if (rc) return rc;
    struct net_device *netdev = device->netdev;
    __builtin_memcpy(netdev->name, "wlan%d", 7);
    netdev->netdev_ops = &iwl9000_netdev_ops;
    netdev->ethtool_ops = &iwl9000_ethtool_ops;
    eth_hw_addr_set(netdev, device->mac);
    netif_carrier_off(netdev);
    netif_napi_add(netdev, &device->napi, iwl9000_napi_poll);
    rc = register_netdev(netdev);
    if (!rc) __atomic_store_n(&device->worker_live, true, __ATOMIC_RELEASE);
    return rc;
}

/** @copydoc iwl9000_netdev_close */
int iwl9000_netdev_close(struct iwl9000_device *device)
{
    __atomic_store_n(&device->worker_live, false, __ATOMIC_RELEASE);
    iwl9000_station_cancel(&device->station);
    iwl9000_transport_cancel(&device->transport);
    if (device->wdev.wiphy) {
        cancel_delayed_work_sync(&device->work);
        iwl9000_scan_complete(&device->station, true);
    }
    if (device->netdev && device->netdev->ifindex) unregister_netdev(device->netdev);
    if (device->napi.dev) netif_napi_del(&device->napi);
    if (device->wdev.wiphy) {
        wiphy_unregister(device->wdev.wiphy);
        wiphy_free(device->wdev.wiphy);
        device->wdev.wiphy = NULL;
    }
    return 0;
}
