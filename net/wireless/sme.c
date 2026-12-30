/* SPDX-License-Identifier: Apache-2.0 */
#include "core.h"
#include <reliefnt/net_ipv6.h>
#include <reliefnt/netlink.h>

static void connection_changed(struct wireless_dev *wdev)
{
    struct net_device *dev = wdev->netdev;
    struct net_interface *iface = net_interface_get(NULL, dev->ifindex);
    if (!iface) return;
    bool usable = iface->up && wdev->connected && !netif_dormant(dev);
    if (!usable) net_arp_forget_interface(NULL, dev->ifindex);
    (void)net_ipv6_link_changed_on(NULL, dev->ifindex, usable);
    netlink_network_changed(NULL);
}

static void notify(struct wireless_dev *wdev, const struct cfg80211_event *event)
{
    struct net_interface *iface = net_interface_get(NULL, wdev->netdev->ifindex);
    if (iface && iface->wlan == wdev) netlink_wlan_event(iface, event);
}

static void release_event(struct wireless_dev *wdev, struct cfg80211_event *event)
{
    cfg80211_put_bss(wdev->wiphy, event->bss);
    kfree(event);
}

static void queue_event(struct wireless_dev *wdev, struct cfg80211_event *event)
{
    unsigned long flags;
    spin_lock_irqsave(&wdev->event_lock, flags);
    if (wdev->registered) {
        list_add_tail(&event->list, &wdev->event_list);
        event = NULL;
    }
    spin_unlock_irqrestore(&wdev->event_lock, flags);
    if (event) release_event(wdev, event);
}

static struct cfg80211_event *next_event(struct wireless_dev *wdev)
{
    unsigned long flags;
    spin_lock_irqsave(&wdev->event_lock, flags);
    struct cfg80211_event *event =
        list_first_entry_or_null(&wdev->event_list, struct cfg80211_event, list);
    if (event) list_del(&event->list);
    spin_unlock_irqrestore(&wdev->event_lock, flags);
    return event;
}

static void release_current_bss(struct wireless_dev *wdev)
{
    struct cfg80211_internal_bss *bss = wdev->links[0].client.current_bss;
    if (!bss) return;
    wdev->links[0].client.current_bss = NULL;
    memset(&wdev->u.client, 0, sizeof(wdev->u.client));
    atomic_dec(&bss->hold);
    cfg80211_put_bss(wdev->wiphy, &bss->pub);
}

static bool valid_ies(const u8 *bytes, size_t len)
{
    if ((len && !bytes) || len > IEEE80211_MAX_DATA_LEN) return false;
    while (len) {
        if (len < 2 || bytes[1] > len - 2) return false;
        size_t size = 2 + bytes[1];
        len -= size;
        bytes += size;
    }
    return true;
}

int cfg80211_connect(struct wireless_dev *wdev, struct cfg80211_connect_params *sme, u32 owner)
{
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
    struct cfg80211_conn *conn = wdev->conn;
    if (!netif_running(wdev->netdev)) return -ENETDOWN;
    if (!rdev->ops->connect) return -EOPNOTSUPP;
    if (!sme->ssid || !sme->ssid_len || sme->ssid_len > IEEE80211_MAX_SSID_LEN ||
        (sme->bssid && !is_valid_ether_addr(sme->bssid)) ||
        (sme->channel && (sme->channel->flags & IEEE80211_CHAN_DISABLED)) ||
        !valid_ies(sme->ie, sme->ie_len)) return -EINVAL;
    if (wdev->connected || conn->connecting) return -EALREADY;
    if (conn->disconnecting || conn->leave_pending) return -EBUSY;
    if ((sme->flags & CONNECT_REQ_EXTERNAL_AUTH_SUPPORT) && !owner) return -EINVAL;
    conn->ssid.ssid_len = sme->ssid_len;
    memcpy(conn->ssid.ssid, sme->ssid, sme->ssid_len);
    if (sme->bssid) memcpy(conn->bssid, sme->bssid, ETH_ALEN);
    else memset(conn->bssid, 0, ETH_ALEN);
    conn->channel = sme->channel;
    conn->control_port = sme->crypto.control_port;
    conn->connecting = true;
    conn->deadline = jiffies + 30 * HZ;
    wdev->conn_owner_nlportid = owner;
    int rc = rdev->ops->connect(wdev->wiphy, wdev->netdev, sme);
    if (rc) {
        wdev->conn_owner_nlportid = 0;
        conn->external_auth = conn->connecting = false;
    }
    return rc;
}

int cfg80211_disconnect(struct wireless_dev *wdev, u16 reason)
{
    struct cfg80211_conn *conn = wdev->conn;
    const struct cfg80211_ops *ops = wiphy_to_rdev(wdev->wiphy)->ops;
    if (!ops->disconnect) return -EOPNOTSUPP;
    if (!reason) return -EINVAL;
    if (conn->disconnecting || (!wdev->connected && !conn->connecting)) return 0;
    int rc = ops->disconnect(wdev->wiphy, wdev->netdev, reason);
    if (rc) return rc;
    conn->disconnecting = true;
    conn->external_auth = false;
    conn->deadline = jiffies + 5 * HZ;
    cfg80211_key_cancel(wdev, -ENOTCONN);
    return 0;
}

void cfg80211_connect_done(struct net_device *dev, struct cfg80211_connect_resp_params *params,
                           gfp_t gfp)
{
    struct wireless_dev *wdev = dev->ieee80211_ptr;
    struct cfg80211_bss *bss = params->links[0].bss;
    const u8 *bssid = params->links[0].bssid;
    bool valid = !params->valid_links && valid_ies(params->req_ie, params->req_ie_len) &&
                 valid_ies(params->resp_ie, params->resp_ie_len);
    size_t size = valid ? params->req_ie_len + params->resp_ie_len : 0;
    struct cfg80211_event *event = kzalloc(sizeof(*event) + size, gfp);
    if (!event) {
        cfg80211_put_bss(wdev->wiphy, bss);
        return;
    }
    event->type = NL80211_CMD_CONNECT;
    event->timed_out = params->status < 0;
    event->timeout_reason = params->timeout_reason;
    event->status = !valid || event->timed_out ? WLAN_STATUS_UNSPECIFIED_FAILURE : params->status;
    event->bss = bss; /* consumes the reference supplied by the driver */
    if (!bssid && bss) bssid = bss->bssid;
    if (bssid) memcpy(event->bssid, bssid, ETH_ALEN);
    if (valid) {
        event->ie_len = params->resp_ie_len;
        event->req_ie_len = params->req_ie_len;
        if (event->ie_len) memcpy(event->data, params->resp_ie, event->ie_len);
        if (event->req_ie_len)
            memcpy(event->data + event->ie_len, params->req_ie, event->req_ie_len);
    }
    queue_event(wdev, event);
}
EXPORT_SYMBOL(cfg80211_connect_done);

void cfg80211_disconnected(struct net_device *dev, u16 reason, const u8 *ie, size_t ie_len,
                           bool locally_generated, gfp_t gfp)
{
    if (!valid_ies(ie, ie_len)) ie_len = 0;
    struct cfg80211_event *event = kzalloc(sizeof(*event) + ie_len, gfp);
    if (!event) return;
    event->type = NL80211_CMD_DISCONNECT;
    event->reason = reason;
    event->local = locally_generated;
    event->ie_len = ie_len;
    if (ie_len) memcpy(event->data, ie, ie_len);
    queue_event(dev->ieee80211_ptr, event);
}
EXPORT_SYMBOL(cfg80211_disconnected);

static bool match_bss(struct cfg80211_conn *conn, struct cfg80211_event *event)
{
    struct cfg80211_internal_bss *bss = bss_from_pub(event->bss);
    return is_valid_ether_addr(event->bssid) &&
        !memcmp(event->bssid, bss->pub.bssid, ETH_ALEN) &&
        (!is_valid_ether_addr(conn->bssid) || !memcmp(conn->bssid, event->bssid, ETH_ALEN)) &&
        (!conn->channel || bss->pub.channel == conn->channel) &&
        conn->ssid.ssid_len == bss->ssid_len &&
        !memcmp(bss->ssid, conn->ssid.ssid, bss->ssid_len);
}

static void process_connect(struct wireless_dev *wdev, struct cfg80211_event *event)
{
    struct cfg80211_conn *conn = wdev->conn;
    if (!conn->connecting) return;
    if (!event->status) {
        if (!event->bss && is_valid_ether_addr(event->bssid))
            event->bss = cfg80211_get_bss(wdev->wiphy, conn->channel, event->bssid,
                conn->ssid.ssid, conn->ssid.ssid_len, IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY);
        if (conn->disconnecting || !netif_running(wdev->netdev) || !event->bss ||
            !match_bss(conn, event)) {
            event->status = WLAN_STATUS_UNSPECIFIED_FAILURE;
            (void)cfg80211_disconnect(wdev, WLAN_REASON_DEAUTH_LEAVING);
        }
    }
    conn->connecting = conn->external_auth = false;
    if (event->status) {
        wdev->conn_owner_nlportid = 0;
        netif_carrier_off(wdev->netdev);
    } else {
        memcpy(wdev->u.client.connected_addr, event->bssid, ETH_ALEN);
        wdev->u.client.ssid_len = conn->ssid.ssid_len;
        memcpy(wdev->u.client.ssid, conn->ssid.ssid, conn->ssid.ssid_len);
        wdev->connected = true;
        wdev->links[0].client.current_bss = bss_from_pub(event->bss);
        atomic_inc(&wdev->links[0].client.current_bss->hold);
        event->bss = NULL;
        if (conn->control_port) netif_dormant_on(wdev->netdev);
        else netif_dormant_off(wdev->netdev);
        netif_carrier_on(wdev->netdev);
        connection_changed(wdev);
    }
    notify(wdev, event);
}

static void process_disconnect(struct wireless_dev *wdev, struct cfg80211_event *event)
{
    struct cfg80211_conn *conn = wdev->conn;
    if (conn->connecting) {
        struct cfg80211_event failed = {
            .type = NL80211_CMD_CONNECT, .status = WLAN_STATUS_UNSPECIFIED_FAILURE,
        };
        memcpy(failed.bssid, conn->bssid, ETH_ALEN);
        process_connect(wdev, &failed);
    }
    conn->disconnecting = false;
    wdev->conn_owner_nlportid = 0;
    cfg80211_key_cancel(wdev, -ENOTCONN);
    if (!wdev->connected) return;
    memcpy(event->bssid, cfg80211_current_bss(wdev)->bssid, ETH_ALEN);
    wdev->connected = false;
    release_current_bss(wdev);
    netif_dormant_off(wdev->netdev);
    netif_carrier_off(wdev->netdev);
    connection_changed(wdev);
    notify(wdev, event);
}

void cfg80211_process_wdev_events(struct wireless_dev *wdev)
{
    struct cfg80211_event *event;
    struct cfg80211_conn *conn = wdev->conn;
    while ((event = next_event(wdev))) {
        if (event->type == NL80211_CMD_CONNECT) process_connect(wdev, event);
        else if (event->type == NL80211_CMD_DISCONNECT) process_disconnect(wdev, event);
        release_event(wdev, event);
    }
    if (conn->leave_pending) {
        cfg80211_leave(wdev);
        return;
    }
    if (!time_after_eq(jiffies, conn->deadline)) return;
    if (conn->connecting && !conn->disconnecting) {
        struct cfg80211_event timeout = {
            .type = NL80211_CMD_CONNECT, .timed_out = true, .status = WLAN_STATUS_UNSPECIFIED_FAILURE,
        };
        memcpy(timeout.bssid, conn->bssid, ETH_ALEN);
        if (cfg80211_disconnect(wdev, WLAN_REASON_DEAUTH_LEAVING)) conn->leave_pending = true;
        process_connect(wdev, &timeout);
    } else if (conn->disconnecting) {
        struct cfg80211_event lost = {
            .type = NL80211_CMD_DISCONNECT, .local = true, .reason = WLAN_REASON_DEAUTH_LEAVING,
        };
        process_disconnect(wdev, &lost);
    }
}

void cfg80211_leave(struct wireless_dev *wdev)
{
    struct cfg80211_conn *conn = wdev->conn;
    wdev->conn_owner_nlportid = 0;
    conn->external_auth = false;
    cfg80211_key_cancel(wdev, -ENETDOWN);
    cfg80211_abort_scan(wdev);
    if (!conn->disconnecting && (conn->connecting || wdev->connected || conn->leave_pending)) {
        const struct cfg80211_ops *ops = wiphy_to_rdev(wdev->wiphy)->ops;
        int rc = ops->disconnect ? ops->disconnect(wdev->wiphy, wdev->netdev,
                                                  WLAN_REASON_DEAUTH_LEAVING) : -EOPNOTSUPP;
        conn->leave_pending = rc == -EBUSY || rc == -EAGAIN;
        conn->disconnecting = !rc;
        conn->deadline = jiffies + 5 * HZ;
    }
    if (wdev->connected || conn->connecting) {
        struct cfg80211_event lost = {
            .type = NL80211_CMD_DISCONNECT, .local = true, .reason = WLAN_REASON_DEAUTH_LEAVING,
        };
        bool pending = conn->disconnecting;
        process_disconnect(wdev, &lost);
        conn->disconnecting = pending;
    }
}

void cfg80211_release_owner(struct net *net, u32 port)
{
    if (!port) return;
    for (u32 id = net_interface_next(net, 0); id; id = net_interface_next(net, id)) {
        struct net_interface *iface = net_interface_get(net, id);
        if (!iface->wlan || iface->wlan->conn_owner_nlportid != port) continue;
        struct net_device *dev = dev_get_by_index(net, id);
        if (!dev) continue;
        cfg80211_leave(dev->ieee80211_ptr);
        dev_put(dev);
    }
}

void cfg80211_release_wdev(struct wireless_dev *wdev)
{
    cancel_delayed_work_sync(&wdev->conn->key_work);
    cfg80211_key_cancel(wdev, -ENODEV);
    struct cfg80211_event *event;
    while ((event = next_event(wdev))) release_event(wdev, event);
    release_current_bss(wdev);
    wdev->connected = false;
    kfree(wdev->conn);
    wdev->conn = NULL;
}

int cfg80211_change_station(struct wireless_dev *wdev, const u8 *bssid, bool authorized)
{
    if (!wdev->connected) return -ENOTCONN;
    if (memcmp(cfg80211_current_bss(wdev)->bssid, bssid, ETH_ALEN)) return -ENOENT;
    if (authorized == netif_dormant(wdev->netdev)) {
        if (authorized) netif_dormant_off(wdev->netdev);
        else netif_dormant_on(wdev->netdev);
        connection_changed(wdev);
    }
    return 0;
}

bool cfg80211_frame_allowed(const struct wireless_dev *wdev, const void *frame, u32 len)
{
    if (!wdev) return true;
    if (!wdev->connected) return false;
    if (!netif_dormant(wdev->netdev)) return true;
    const u8 *ethernet = frame;
    return ethernet && len >= ETH_HLEN && ethernet[12] == 0x88 && ethernet[13] == 0x8e;
}
