/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/module.h>
#include <linux/printk.h>
#include "../../../ethernet.h"
#include <linux/pci.h>
#include <linux/errno.h>
#include "transport.h"
#include <linux/array_size.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>

#define IVSHMEM_VENDOR 0x1af4u
#define IVSHMEM_DEVICE 0x1110u
#define IVSHMEM_BAR_INDEX 2u

struct qemu_wlan_device {
    struct pci_dev *pdev;
    struct net_device *netdev;
    struct napi_struct napi;
    struct qemu_wlan_region *region;
    struct wireless_dev wdev;
    struct ieee80211_supported_band band;
    struct ieee80211_channel channels[3];
    struct cfg80211_scan_request *scan;
    struct delayed_work work;
    u64 sequence, scan_token, join_token, leave_token, association;
    unsigned long scan_deadline, join_deadline, leave_deadline;
    bool closing;
    uint8_t mac[6];
};

/** @brief Submit an Ethernet frame to the associated AP.
 * @param context Pinned device. @param frame Borrowed frame.
 * @param length Frame bytes. @return Zero or negative errno without waiting for the backend.
 */
static int qemu_wlan_send(void *context, const void *frame, uint32_t length)
{
    struct qemu_wlan_device *device = context;
    struct qemu_wlan_region *region = device->region;
    if (!device->association) return -ENETDOWN;
    if (length < 14 || length > QEMU_WLAN_FRAME_BYTES) return -EMSGSIZE;
    uint32_t position;
    if (!qemu_wlan_write_slot(&region->tx, &position)) return -ENOBUFS;
    struct qemu_wlan_frame *slot = &region->transmit[position % QEMU_WLAN_RING_SLOTS];
    slot->association = device->association;
    slot->length = length;
    __builtin_memcpy(slot->data, frame, length);
    qemu_wlan_publish(&region->tx, position);
    return 0;
}

/** @brief Receive one frame for the current association.
 * @param context Pinned device. @param frame Writable output. @param capacity Output bytes.
 * @param out_length Receives the actual bytes. @return One, zero or negative errno.
 */
static int qemu_wlan_receive(void *context, void *frame, uint32_t capacity, uint32_t *out_length)
{
    struct qemu_wlan_device *device = context;
    struct qemu_wlan_region *region = device->region;
    uint32_t position;
    if (!qemu_wlan_read_slot(&region->rx, &position)) return 0;
    const struct qemu_wlan_frame *slot = &region->receive[position % QEMU_WLAN_RING_SLOTS];
    uint32_t length = slot->length;
    int rc = 1;
    if (!device->association || slot->association != device->association)
        rc = -EBADMSG;
    else if (length < 14 || length > QEMU_WLAN_FRAME_BYTES || length > capacity)
        rc = -EMSGSIZE;
    else {
        __builtin_memcpy(frame, slot->data, length);
        *out_length = length;
    }
    qemu_wlan_release(&region->rx, position);
    return rc;
}

static int qemu_wlan_command(struct qemu_wlan_device *device, struct qemu_wlan_request *request)
{
    struct qemu_wlan_region *region = device->region;
    u32 position;
    if (!qemu_wlan_write_slot(&region->commands, &position)) return -EBUSY;
    if (!++device->sequence) ++device->sequence;
    request->token = device->sequence;
    region->request[position % QEMU_WLAN_RING_SLOTS] = *request;
    qemu_wlan_publish(&region->commands, position);
    return 0;
}

static int qemu_wlan_scan(struct wiphy *wiphy, struct cfg80211_scan_request *scan)
{
    (void)wiphy;
    struct qemu_wlan_device *device = netdev_priv(scan->wdev->netdev);
    if (device->scan || device->join_token || device->leave_token) return -EBUSY;
    if (scan->n_ssids > 1 || scan->ie_len) return -EOPNOTSUPP;
    struct qemu_wlan_request request = { .command = QEMU_WLAN_SCAN };
    if (scan->n_channels == 1) request.target.frequency = scan->channels[0]->center_freq;
    if (scan->n_ssids) {
        request.target.ssid_len = scan->ssids->ssid_len;
        __builtin_memcpy(request.target.ssid, scan->ssids->ssid, request.target.ssid_len);
    }
    if (is_valid_ether_addr(scan->bssid))
        __builtin_memcpy(request.target.bssid, scan->bssid, ETH_ALEN);
    int rc = qemu_wlan_command(device, &request);
    if (rc) return rc;
    device->scan = scan;
    device->scan_token = request.token;
    device->scan_deadline = jiffies + 20 * HZ;
    return 0;
}

static void qemu_wlan_finish_scan(struct qemu_wlan_device *device, bool aborted)
{
    struct cfg80211_scan_request *scan = device->scan;
    struct cfg80211_scan_info info = { .aborted = aborted };
    device->scan = NULL;
    device->scan_token = 0;
    if (scan) cfg80211_scan_done(scan, &info);
}

static void qemu_wlan_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev)
{
    (void)wiphy;
    qemu_wlan_finish_scan(netdev_priv(wdev->netdev), true);
}

static int qemu_wlan_connect(struct wiphy *wiphy, struct net_device *dev,
                              struct cfg80211_connect_params *sme)
{
    (void)wiphy;
    struct qemu_wlan_device *device = netdev_priv(dev);
    if (device->scan || device->join_token || device->leave_token) return -EBUSY;
    if (sme->crypto.wpa_versions || sme->crypto.n_ciphers_pairwise || sme->crypto.cipher_group ||
        sme->crypto.n_akm_suites || sme->mfp || sme->privacy || sme->key_len ||
        (sme->auth_type != NL80211_AUTHTYPE_AUTOMATIC && sme->auth_type != NL80211_AUTHTYPE_OPEN_SYSTEM))
        return -EOPNOTSUPP;
    /* wpa_supplicant supplies the current operating class and supported
     * classes even for an open BSS. The virtual radio is 2.4 GHz only. */
    if (sme->ie_len) {
        const struct element *elem;
        for_each_element(elem, sme->ie, sme->ie_len) {
            enum nl80211_band band;
            if (elem->id != WLAN_EID_SUPPORTED_REGULATORY_CLASSES || !elem->datalen ||
                !ieee80211_operating_class_to_band(elem->data[0], &band) ||
                band != NL80211_BAND_2GHZ) return -EOPNOTSUPP;
        }
    }
    struct qemu_wlan_request request = { .command = QEMU_WLAN_CONNECT };
    if (sme->channel) request.target.frequency = sme->channel->center_freq;
    if (sme->bssid) __builtin_memcpy(request.target.bssid, sme->bssid, ETH_ALEN);
    request.target.ssid_len = sme->ssid_len;
    __builtin_memcpy(request.target.ssid, sme->ssid, sme->ssid_len);
    int rc = qemu_wlan_command(device, &request);
    if (!rc) {
        device->join_token = request.token;
        device->join_deadline = jiffies + 5 * HZ;
    }
    return rc;
}

static int qemu_wlan_disconnect(struct wiphy *wiphy, struct net_device *dev, u16 reason)
{
    (void)wiphy;
    struct qemu_wlan_device *device = netdev_priv(dev);
    struct qemu_wlan_request request = { .command = QEMU_WLAN_DISCONNECT, .reason = reason };
    int rc = qemu_wlan_command(device, &request);
    if (rc) return rc;
    qemu_wlan_finish_scan(device, true);
    device->join_token = 0;
    device->leave_token = request.token;
    device->leave_deadline = jiffies + 5 * HZ;
    return 0;
}

static const struct cfg80211_ops qemu_wlan_ops = {
    .scan = qemu_wlan_scan, .abort_scan = qemu_wlan_abort_scan,
    .connect = qemu_wlan_connect, .disconnect = qemu_wlan_disconnect,
};

static struct cfg80211_bss *qemu_wlan_bss(struct qemu_wlan_device *device,
                                           const struct qemu_wlan_event *event)
{
    const struct qemu_wlan_target *target = &event->bss.network;
    struct wiphy *wiphy = device->wdev.wiphy;
    if (target->ssid_len > IEEE80211_MAX_SSID_LEN || target->frequency > UINT32_MAX / 1000)
        return NULL;
    struct ieee80211_channel *chan = ieee80211_get_channel(wiphy, target->frequency);
    if (!chan) return NULL;
    if (event->type == QEMU_WLAN_SCAN_BSS) {
        struct cfg80211_scan_request *scan = device->scan;
        if (!scan || !event->token || event->token != device->scan_token) return NULL;
        if (scan->n_ssids && scan->ssids->ssid_len &&
            (scan->ssids->ssid_len != target->ssid_len ||
             __builtin_memcmp(scan->ssids->ssid, target->ssid, target->ssid_len))) return NULL;
        if (is_valid_ether_addr(scan->bssid) &&
            __builtin_memcmp(scan->bssid, target->bssid, ETH_ALEN)) return NULL;
        u32 i;
        for (i = 0; i < scan->n_channels && scan->channels[i] != chan; ++i) { }
        if (i == scan->n_channels) return NULL;
    }
    u8 ie[2 + IEEE80211_MAX_SSID_LEN] = { WLAN_EID_SSID, target->ssid_len };
    __builtin_memcpy(ie + 2, target->ssid, target->ssid_len);
    struct cfg80211_inform_bss data = {
        .chan = chan, .signal = event->bss.signal_mbm, .boottime_ns = ktime_get_boottime_ns(),
    };
    return cfg80211_inform_bss_data(wiphy, &data, CFG80211_BSS_FTYPE_BEACON,
        target->bssid, 0, event->bss.capability, event->bss.beacon_interval,
        ie, 2 + target->ssid_len, GFP_KERNEL);
}

static void qemu_wlan_event(struct qemu_wlan_device *device, const struct qemu_wlan_event *event)
{
    struct net_device *dev = device->netdev;
    struct wiphy *wiphy = device->wdev.wiphy;
    if (!event->token) return;
    switch (event->type) {
    case QEMU_WLAN_SCAN_BSS:
        cfg80211_put_bss(wiphy, qemu_wlan_bss(device, event));
        break;
    case QEMU_WLAN_SCAN_DONE:
        if (event->token == device->scan_token)
            qemu_wlan_finish_scan(device, event->status || event->timed_out);
        break;
    case QEMU_WLAN_CONNECT_RESULT: {
        if (event->token != device->join_token) break;
        device->join_token = 0;
        struct cfg80211_bss *bss = event->status || event->timed_out ? NULL : qemu_wlan_bss(device, event);
        int status = event->timed_out ? -1 : event->status;
        if (!bss && !status) status = WLAN_STATUS_UNSPECIFIED_FAILURE;
        device->association = !status ? event->token : 0;
        cfg80211_connect_bss(dev, event->bss.network.bssid, bss, NULL, 0, NULL, 0,
                             status, GFP_KERNEL, NL80211_TIMEOUT_UNSPECIFIED);
        break;
    }
    case QEMU_WLAN_LINK_LOST: {
        bool local = event->token == device->leave_token;
        if (!local && event->token != device->association) break;
        device->leave_token = device->association = 0;
        cfg80211_disconnected(dev, event->reason, NULL, 0, local, GFP_KERNEL);
        break;
    }
    }
}

static void qemu_wlan_work(struct work_struct *work)
{
    struct qemu_wlan_device *device = container_of(to_delayed_work(work), struct qemu_wlan_device, work);
    struct qemu_wlan_region *region = device->region;
    if (device->closing) return;
    if (!mutex_trylock(&device->wdev.wiphy->mtx)) goto again;
    for (unsigned int i = 0; i < QEMU_WLAN_RING_SLOTS; ++i) {
        u32 pos;
        if (!qemu_wlan_read_slot(&region->events, &pos)) break;
        struct qemu_wlan_event event = region->event[pos % QEMU_WLAN_RING_SLOTS];
        qemu_wlan_release(&region->events, pos);
        qemu_wlan_event(device, &event);
    }
    if (device->scan && time_after_eq(jiffies, device->scan_deadline))
        qemu_wlan_finish_scan(device, true);
    if (device->join_token && time_after_eq(jiffies, device->join_deadline)) {
        /* A cancelled join has only one terminal indication. The transport
         * cleanup is ordered before the next join, but its acknowledgement
         * must never be delivered as a disconnect for the new association. */
        struct qemu_wlan_request cancel = {
            .command = QEMU_WLAN_DISCONNECT, .reason = WLAN_REASON_DEAUTH_LEAVING,
        };
        device->join_token = 0;
        (void)qemu_wlan_command(device, &cancel);
        cfg80211_connect_timeout(device->netdev, NULL, NULL, 0, GFP_KERNEL, NL80211_TIMEOUT_UNSPECIFIED);
    }
    if (device->leave_token && time_after_eq(jiffies, device->leave_deadline)) {
        device->leave_token = device->association = 0;
        cfg80211_disconnected(device->netdev, WLAN_REASON_DEAUTH_LEAVING, NULL, 0, true, GFP_KERNEL);
    }
    wiphy_unlock(device->wdev.wiphy);
again:
    if (!device->closing && (netif_running(device->netdev) || device->leave_token))
        schedule_delayed_work(&device->work, 1);
}

static int qemu_wlan_stop(struct net_device *dev)
{
    struct qemu_wlan_device *device = netdev_priv(dev);
    netif_stop_queue(dev);
    napi_disable(&device->napi);
    return 0;
}

static int qemu_wlan_open(struct net_device *dev)
{
    struct qemu_wlan_device *device = netdev_priv(dev);
    napi_enable(&device->napi);
    netif_start_queue(dev);
    schedule_delayed_work(&device->work, 0);
    return 0;
}

static netdev_tx_t qemu_wlan_xmit(struct sk_buff *skb, struct net_device *dev)
{
    int rc = skb_linearize(skb);
    if (!rc) rc = qemu_wlan_send(netdev_priv(dev), skb->data, skb->len);
    return ethernet_tx_complete(dev, skb, rc);
}

static int qemu_wlan_napi_poll(struct napi_struct *napi, int budget)
{
    int done = 0;
    while (done < budget) {
        struct sk_buff *skb = ethernet_rx_buffer(napi, QEMU_WLAN_FRAME_BYTES);
        if (!skb) break;
        u32 length = 0;
        int rc = qemu_wlan_receive(netdev_priv(napi->dev), skb->data,
                                   QEMU_WLAN_FRAME_BYTES, &length);
        if (!rc) break;
        ethernet_rx_complete(napi, rc, length);
        ++done;
        if (rc < 0) break;
    }
    if (done < budget) napi_complete_done(napi, done);
    return done;
}

static const struct net_device_ops qemu_wlan_netdev_ops = {
    .ndo_open = qemu_wlan_open, .ndo_stop = qemu_wlan_stop, .ndo_start_xmit = qemu_wlan_xmit,
};

static int qemu_wlan_register_wiphy(struct qemu_wlan_device *device)
{
    static struct ieee80211_rate rates[] = {
        { .bitrate = 10 }, { .bitrate = 20 }, { .bitrate = 55 }, { .bitrate = 110 },
        { .bitrate = 60 }, { .bitrate = 90 }, { .bitrate = 120 }, { .bitrate = 180 },
        { .bitrate = 240 }, { .bitrate = 360 }, { .bitrate = 480 }, { .bitrate = 540 },
    };
    struct wiphy *wiphy = wiphy_new(&qemu_wlan_ops, 0);
    if (!wiphy) return -ENOMEM;
    set_wiphy_dev(wiphy, &device->pdev->dev);
    wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
    wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
    wiphy->max_scan_ssids = 1;
    __builtin_memcpy(wiphy->perm_addr, device->mac, ETH_ALEN);
    for (unsigned i = 0; i < ARRAY_SIZE(device->channels); ++i) {
        u16 channel = 1 + i * 5;
        device->channels[i].hw_value = channel;
        device->channels[i].center_freq = ieee80211_channel_to_frequency(channel, NL80211_BAND_2GHZ);
    }
    device->band = (struct ieee80211_supported_band) {
        .channels = device->channels, .n_channels = ARRAY_SIZE(device->channels),
        .bitrates = rates, .n_bitrates = ARRAY_SIZE(rates),
    };
    wiphy->bands[NL80211_BAND_2GHZ] = &device->band;
    int rc = wiphy_register(wiphy);
    if (rc) { wiphy_free(wiphy); return rc; }
    device->wdev.wiphy = wiphy;
    device->wdev.iftype = NL80211_IFTYPE_STATION;
    device->wdev.netdev = device->netdev;
    device->netdev->ieee80211_ptr = &device->wdev;
    INIT_DELAYED_WORK(&device->work, qemu_wlan_work);
    return 0;
}

/** @brief Map one assigned ivshmem BAR only if it presents the test protocol.
 * @param device Exclusive PCI function. @return Zero or a negative Linux errno.
 */
static int qemu_wlan_map(struct qemu_wlan_device *device)
{
    struct pci_dev *pdev = device->pdev;
    struct resource *res = pci_resource_n(pdev, IVSHMEM_BAR_INDEX);
    if (resource_type(res) != IORESOURCE_MEM || !(res->flags & IORESOURCE_MEM_64) ||
        resource_size(res) < QEMU_WLAN_REGION_BYTES) return -ENODEV;
    int rc = pcim_enable_device(pdev);
    if (rc) return rc;
    rc = pcim_request_region(pdev, IVSHMEM_BAR_INDEX, "qemu-wlan");
    if (rc) return rc;
    struct qemu_wlan_region *region = pcim_iomap_range(pdev, IVSHMEM_BAR_INDEX,
                                                       0, QEMU_WLAN_REGION_BYTES);
    if (IS_ERR(region)) return PTR_ERR(region);
    static const uint8_t empty[6];
    if (__atomic_load_n(&region->signature, __ATOMIC_ACQUIRE) != QEMU_WLAN_SIGNATURE ||
        region->version != QEMU_WLAN_VERSION || region->size != QEMU_WLAN_REGION_BYTES ||
        __atomic_load_n(&region->guest_online, __ATOMIC_RELAXED) ||
        (region->mac[0] & 1) || !__builtin_memcmp(region->mac, empty, sizeof(empty))) {
        return -ENODEV;
    }
    device->region = region;
    __builtin_memcpy(device->mac, region->mac, sizeof(device->mac));
    return 0;
}

static const struct pci_device_id qemu_wlan_ids[] = {
    { PCI_DEVICE(IVSHMEM_VENDOR, IVSHMEM_DEVICE) },
    { }
};
MODULE_DEVICE_TABLE(pci, qemu_wlan_ids);

static int qemu_wlan_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    struct net_device *netdev = alloc_etherdev(sizeof(struct qemu_wlan_device));
    int rc = -ENOMEM;
    if (!netdev) return -ENOMEM;
    struct qemu_wlan_device *device = netdev_priv(netdev);
    device->pdev = pdev;
    device->netdev = netdev;
    rc = qemu_wlan_map(device);
    if (rc) goto free;
    rc = qemu_wlan_register_wiphy(device);
    if (rc) goto free;
    SET_NETDEV_DEV(netdev, &pdev->dev);
    __builtin_memcpy(netdev->name, "wlan%d", 7);
    netdev->netdev_ops = &qemu_wlan_netdev_ops;
    eth_hw_addr_set(netdev, device->mac);
    netif_carrier_off(netdev);
    netif_napi_add(netdev, &device->napi, qemu_wlan_napi_poll);
    rc = register_netdev(netdev);
    if (rc) {
        wiphy_unregister(device->wdev.wiphy);
        wiphy_free(device->wdev.wiphy);
        netif_napi_del(&device->napi);
        goto free;
    }
    pci_set_drvdata(pdev, device);
    __atomic_store_n(&device->region->guest_online, 1, __ATOMIC_RELEASE);
    pr_info("[qemu-wlan] %s registered station ifindex=%u\n", pci_name(pdev), netdev->ifindex);
    return 0;
free:
    free_netdev(netdev);
    return rc;
}

static void qemu_wlan_remove(struct pci_dev *pdev)
{
    struct qemu_wlan_device *device = pci_get_drvdata(pdev);
    device->closing = true;
    cancel_delayed_work_sync(&device->work);
    qemu_wlan_finish_scan(device, true);
    pci_set_drvdata(pdev, NULL);
    unregister_netdev(device->netdev);
    __atomic_store_n(&device->region->guest_online, 0, __ATOMIC_RELEASE);
    wiphy_unregister(device->wdev.wiphy);
    wiphy_free(device->wdev.wiphy);
    netif_napi_del(&device->napi);
    free_netdev(device->netdev);
}

static struct pci_driver qemu_wlan_pci_driver = {
    .name = "qemu-wlan", .id_table = qemu_wlan_ids,
    .probe = qemu_wlan_probe, .remove = qemu_wlan_remove,
};

module_pci_driver(qemu_wlan_pci_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT QEMU ivshmem FullMAC Wi-Fi station");
