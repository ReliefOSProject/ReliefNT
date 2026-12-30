/* SPDX-License-Identifier: Apache-2.0 */
#include "core.h"

/* External authentication is delivered to the socket owning CONNECT. No
 * pointers into a driver's stack are retained beyond this function. */
int cfg80211_external_auth_request(struct net_device *dev,
                                    struct cfg80211_external_auth_params *params, gfp_t gfp)
{
    (void)gfp;
    struct wireless_dev *wdev = dev->ieee80211_ptr;
    struct cfg80211_conn *conn = wdev->conn;
    if (!wdev->conn_owner_nlportid || !conn || !conn->connecting || conn->disconnecting)
        return -EINVAL;
    if (params->ssid.ssid_len != conn->ssid.ssid_len ||
        memcmp(params->ssid.ssid, conn->ssid.ssid, conn->ssid.ssid_len) ||
        !is_valid_ether_addr(params->bssid) ||
        (is_valid_ether_addr(conn->bssid) &&
         memcmp(params->bssid, conn->bssid, ETH_ALEN))) return -EINVAL;
    struct net_interface *iface = net_interface_get(NULL, dev->ifindex);
    if (!iface || iface->wlan != wdev) return -ENODEV;
    struct cfg80211_event event = { .type = NL80211_CMD_EXTERNAL_AUTH, .auth = *params };
    event.auth.pmkid = NULL;
    int rc = netlink_wlan_event(iface, &event);
    if (rc) return rc;
    conn->external_auth = params->action == NL80211_EXTERNAL_AUTH_START;
    conn->auth = event.auth;
    return 0;
}
EXPORT_SYMBOL(cfg80211_external_auth_request);

bool cfg80211_rx_mgmt_ext(struct wireless_dev *wdev, struct cfg80211_rx_info *info)
{
    if (!wdev || !wdev->netdev || !netif_running(wdev->netdev) || !info || !info->buf ||
        info->len < 24 || info->len > IEEE80211_MAX_DATA_LEN || info->freq <= 0 ||
        !ieee80211_get_channel_khz(wdev->wiphy, info->freq)) return false;
    struct net_interface *iface = net_interface_get(NULL, wdev->netdev->ifindex);
    if (!iface || iface->wlan != wdev) return false;
    struct cfg80211_event *event = kzalloc(sizeof(*event) + info->len, GFP_ATOMIC);
    if (!event) return false;
    event->type = NL80211_CMD_FRAME;
    event->frequency = KHZ_TO_MHZ(info->freq);
    event->sig_dbm = info->sig_dbm;
    event->ie_len = info->len;
    memcpy(event->data, info->buf, info->len);
    int rc = netlink_wlan_event(iface, event);
    kfree(event);
    return !rc;
}
EXPORT_SYMBOL(cfg80211_rx_mgmt_ext);
