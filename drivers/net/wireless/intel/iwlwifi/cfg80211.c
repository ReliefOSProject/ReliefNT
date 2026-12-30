/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/string.h>
#include "platform.h"
#include "transport_internal.h"
#include "auth.h"
#include <linux/array_size.h>
#include <linux/errno.h>

static int submit(struct iwl9000_device *device, struct iwl9000_mlme_request *request)
{
    if (!++device->station.sequence) ++device->station.sequence;
    request->token = device->station.sequence;
    int rc = iwl9000_station_submit(&device->station, request);
    if (!rc) iwl9000_netdev_notify(device);
    return rc;
}

static int iwl9000_scan(struct wiphy *wiphy, struct cfg80211_scan_request *scan)
{
    struct iwl9000_device *device = netdev_priv(scan->wdev->netdev);
    struct iwl9000_mlme_request request = { .command = NL80211_CMD_TRIGGER_SCAN };
    if (device->station.scan_request) return -EBUSY;
    if (scan->n_ssids > 1 || scan->ie_len) return -EOPNOTSUPP;
    if (scan->n_ssids) {
        request.target.ssid_len = scan->ssids[0].ssid_len;
        __builtin_memcpy(request.target.ssid, scan->ssids[0].ssid, request.target.ssid_len);
    }
    if (is_valid_ether_addr(scan->bssid))
        __builtin_memcpy(request.target.bssid, scan->bssid, ETH_ALEN);
    for (u32 i = 0; i < scan->n_channels; ++i) {
        const struct ieee80211_channel *chan = scan->channels[i];
        if (chan->hw_value >= IWL9000_NVM_CHANNELS || &device->channels[chan->hw_value] != chan ||
            (chan->flags & IEEE80211_CHAN_DISABLED)) return -EINVAL;
        request.target.channel_mask |= BIT_ULL(chan->hw_value);
    }
    if (scan->n_channels == 1) request.target.frequency = scan->channels[0]->center_freq;
    int rc = submit(device, &request);
    if (!rc) device->station.scan_request = scan;
    (void)wiphy;
    return rc;
}

static void iwl9000_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev)
{
    (void)wiphy;
    struct iwl9000_device *device = netdev_priv(wdev->netdev);
    if (device->station.scan_request) {
        device->station.abort_scan = true;
        iwl9000_netdev_notify(device);
    }
}

static int iwl9000_connect(struct wiphy *wiphy, struct net_device *dev,
                           struct cfg80211_connect_params *sme)
{
    struct iwl9000_device *device = netdev_priv(dev);
    const struct cfg80211_crypto_settings *crypto = &sme->crypto;
    if (sme->ie_len > IWL9000_ASSOC_IE_MAX || crypto->n_akm_suites > 1 ||
        crypto->n_ciphers_pairwise > 1 || sme->key_len || crypto->control_port_over_nl80211 ||
        crypto->psk || crypto->sae_pwd || (crypto->wpa_versions && !wiphy->n_cipher_suites))
        return -EOPNOTSUPP;
    struct iwl9000_mlme_request request = { .command = NL80211_CMD_CONNECT };
    if (sme->channel) request.target.frequency = sme->channel->center_freq;
    if (sme->bssid) __builtin_memcpy(request.target.bssid, sme->bssid, ETH_ALEN);
    request.target.ssid_len = sme->ssid_len;
    __builtin_memcpy(request.target.ssid, sme->ssid, sme->ssid_len);
    struct iwl9000_connect_security *security = &request.security;
    security->wpa_versions = crypto->wpa_versions;
    security->group_cipher = crypto->cipher_group;
    if (crypto->n_ciphers_pairwise) security->pairwise_cipher = crypto->ciphers_pairwise[0];
    if (crypto->n_akm_suites) security->akm_suite = crypto->akm_suites[0];
    security->auth_type = sme->auth_type;
    security->mfp = sme->mfp;
    if (sme->privacy) security->flags |= IWL9000_CONNECT_PRIVACY;
    if (crypto->control_port_no_encrypt) security->flags |= IWL9000_CONNECT_CONTROL_PORT_NO_ENCRYPT;
    if (sme->flags & CONNECT_REQ_EXTERNAL_AUTH_SUPPORT)
        security->flags |= IWL9000_CONNECT_EXTERNAL_AUTH;
    security->ie_length = sme->ie_len;
    if (sme->ie_len) __builtin_memcpy(security->ies, sme->ie, sme->ie_len);
    return submit(device, &request);
}

static int iwl9000_disconnect(struct wiphy *wiphy, struct net_device *dev, u16 reason)
{
    (void)wiphy;
    struct iwl9000_mlme_request request = {
        .command = NL80211_CMD_DISCONNECT, .reason = reason,
    };
    return submit(netdev_priv(dev), &request);
}

/* The wiphy mutex serializes the firmware command with station servicing.
 * cfg80211 owns params and any request bytes only for this invocation. */
static int update_key(struct net_device *dev, int link_id, struct iwl9000_key_request *request,
                       const u8 *mac_addr)
{
    struct iwl9000_device *device = netdev_priv(dev);
    struct iwl9000_station *station = &device->station;
    if (link_id >= 0) return -EOPNOTSUPP;
    if (station->closing || !station->online) return -ENETDOWN;
    u64 association = station->association;
    if (!association) return -ENOTCONN;
    if (request->pairwise &&
        (!mac_addr || __builtin_memcmp(mac_addr, station->associated_bssid, ETH_ALEN)))
        return -ENOENT;
    int rc = iwl9000_key_update(&station->keys, &station->context, request);
    if (iwl9000_transport_error(station->transport)) iwl9000_netdev_notify(device);
    if (!rc && (station->closing || station->association != association)) return -ENOTCONN;
    return rc;
}

static int iwl9000_add_key(struct wiphy *wiphy, struct net_device *dev, int link_id,
                           u8 index, bool pairwise, const u8 *mac_addr, struct key_params *params)
{
    (void)wiphy;
    struct iwl9000_key_request key = {
        .operation = IWL9000_KEY_INSTALL, .index = index, .pairwise = pairwise,
        .cipher = params->cipher, .mode = params->mode,
    };
    if (!params->key || params->key_len != 16 || (params->seq_len &&
        (!params->seq || params->seq_len != sizeof(key.sequence)))) return -EINVAL;
    key.key_length = params->key_len;
    key.sequence_length = params->seq_len;
    __builtin_memcpy(key.key, params->key, key.key_length);
    if (key.sequence_length) __builtin_memcpy(key.sequence, params->seq, key.sequence_length);
    int rc = update_key(dev, link_id, &key, mac_addr);
    memzero_explicit(&key, sizeof(key));
    return rc;
}

static int iwl9000_del_key(struct wiphy *wiphy, struct net_device *dev, int link_id,
                           u8 index, bool pairwise, const u8 *mac_addr)
{
    (void)wiphy;
    struct iwl9000_key_request key = {
        .operation = IWL9000_KEY_REMOVE, .index = index, .pairwise = pairwise,
    };
    return update_key(dev, link_id, &key, mac_addr);
}

static int iwl9000_default_key(struct wiphy *wiphy, struct net_device *dev, int link_id,
                               u8 index, bool unicast, bool multicast)
{
    (void)wiphy;
    if (!unicast && !multicast) return -EINVAL;
    struct iwl9000_key_request key = { .operation = IWL9000_KEY_DEFAULT, .index = index };
    return update_key(dev, link_id, &key, NULL);
}

static int iwl9000_default_mgmt_key(struct wiphy *wiphy, struct net_device *dev,
                                    int link_id, u8 index)
{
    (void)wiphy;
    struct iwl9000_key_request key = { .operation = IWL9000_KEY_DEFAULT_MGMT, .index = index };
    return update_key(dev, link_id, &key, NULL);
}

static int iwl9000_external_auth(struct wiphy *wiphy, struct net_device *dev,
                                 struct cfg80211_external_auth_params *auth)
{
    (void)wiphy;
    struct iwl9000_device *device = netdev_priv(dev);
    struct iwl9000_station *station = &device->station;
    unsigned long flags;
    spin_lock_irqsave(&station->lock, flags);
    int rc = 0;
    if (station->closing || !station->online) rc = -ENETDOWN;
    else if (!station->auth_token || station->auth_status_pending ||
             __builtin_memcmp(auth->bssid, station->auth_peer.bss.network.bssid, ETH_ALEN))
        rc = -ENOTCONN;
    else {
        station->auth_status = auth->status;
        station->auth_has_pmkid = auth->pmkid != NULL;
        if (auth->pmkid) __builtin_memcpy(station->auth_pmkid, auth->pmkid, WLAN_PMKID_LEN);
        station->auth_status_pending = true;
    }
    spin_unlock_irqrestore(&station->lock, flags);
    if (!rc) iwl9000_netdev_notify(device);
    return rc;
}

static int iwl9000_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
                            struct cfg80211_mgmt_tx_params *params, u64 *cookie)
{
    (void)wiphy;
    struct iwl9000_device *device = netdev_priv(wdev->netdev);
    struct iwl9000_station *station = &device->station;
    if (!params->dont_wait_for_ack || params->offchan || params->link_id >= 0) return -EOPNOTSUPP;
    if (params->len > sizeof(station->auth_frames[0].bytes)) return -EMSGSIZE;
    unsigned long flags;
    spin_lock_irqsave(&station->lock, flags);
    int rc = 0;
    u32 freq = station->auth_peer.bss.network.frequency;
    if (station->closing || !station->online) rc = -ENETDOWN;
    else if (!station->auth_token || station->auth_status_pending) rc = -ENOTCONN;
    else if (params->chan && params->chan->center_freq != freq) rc = -EINVAL;
    else if (params->no_cck && freq < 2500) rc = -EOPNOTSUPP;
    else if (station->auth_count == IWL9000_AUTH_TX_SLOTS) rc = -ENOBUFS;
    else {
        rc = iwl9000_auth_validate(station->mac, &station->auth_peer, params->buf, params->len, false);
        if (!rc) {
            unsigned int index = (station->auth_read + station->auth_count) % IWL9000_AUTH_TX_SLOTS;
            station->auth_frames[index].length = params->len;
            __builtin_memcpy(station->auth_frames[index].bytes, params->buf, params->len);
            ++station->auth_count;
            if (cookie) *cookie = ++station->sequence;
        }
    }
    spin_unlock_irqrestore(&station->lock, flags);
    if (!rc) iwl9000_netdev_notify(device);
    return rc;
}

static const struct cfg80211_ops iwl9000_cfg80211_ops = {
    .scan = iwl9000_scan, .abort_scan = iwl9000_abort_scan,
    .connect = iwl9000_connect, .disconnect = iwl9000_disconnect,
    .add_key = iwl9000_add_key, .del_key = iwl9000_del_key,
    .set_default_key = iwl9000_default_key, .set_default_mgmt_key = iwl9000_default_mgmt_key,
    .external_auth = iwl9000_external_auth, .mgmt_tx = iwl9000_mgmt_tx,
};

/* The firmware's current MCC limits may be stricter than the immutable NVM
 * channels. Keep channel objects stable while reflecting that changing state. */
void iwl9000_update_channels(struct iwl9000_device *device)
{
    const struct iwl9000_regulatory *profile = &device->radio.regulatory;
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        const struct iwl9000_nvm_channel *reg = &profile->channels[i];
        struct ieee80211_channel *chan = &device->channels[i];
        u32 flags = 0;
        if (!profile->ready || !reg->enabled) flags |= IEEE80211_CHAN_DISABLED;
        if (!(reg->flags & IWM_NVM_CHANNEL_ACTIVE)) flags |= IEEE80211_CHAN_NO_IR;
        if (reg->flags & (IWM_NVM_CHANNEL_RADAR | IWM_NVM_CHANNEL_DFS))
            flags |= IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR;
        chan->flags = flags;
    }
}

int iwl9000_register_wiphy(struct iwl9000_device *device)
{
    static const u32 ciphers[] = { WLAN_CIPHER_SUITE_CCMP, WLAN_CIPHER_SUITE_AES_CMAC };
    static const u32 akms[] = { WLAN_AKM_SUITE_PSK, WLAN_AKM_SUITE_SAE };
    static struct ieee80211_rate rates[] = {
        { .bitrate = 10 }, { .bitrate = 20 }, { .bitrate = 55 }, { .bitrate = 110 },
        { .bitrate = 60 }, { .bitrate = 90 }, { .bitrate = 120 }, { .bitrate = 180 },
        { .bitrate = 240 }, { .bitrate = 360 }, { .bitrate = 480 }, { .bitrate = 540 },
    };
    struct wiphy *wiphy = wiphy_new(&iwl9000_cfg80211_ops, 0);
    if (!wiphy) return -ENOMEM;
    set_wiphy_dev(wiphy, &device->pdev->dev);
    wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
    wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
    wiphy->max_scan_ssids = 1;
    __builtin_memcpy(wiphy->perm_addr, device->mac, ETH_ALEN);
    if (iwl9000_firmware_key_version(&device->firmware)) {
        bool pmf = device->firmware.flags & IWM_UCODE_TLV_FLAGS_MFP;
        wiphy->cipher_suites = ciphers;
        wiphy->n_cipher_suites = pmf ? ARRAY_SIZE(ciphers) : 1;
        wiphy->akm_suites = akms;
        wiphy->n_akm_suites = pmf ? ARRAY_SIZE(akms) : 1;
        if (pmf) {
            wiphy->features |= NL80211_FEATURE_SAE;
            wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_MFP_OPTIONAL);
        }
    }
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        const struct iwl9000_nvm_channel *nvm = &device->radio.nvm.channels[i];
        int band = nvm->number <= 14 ? NL80211_BAND_2GHZ : NL80211_BAND_5GHZ;
        struct ieee80211_supported_band *sband = &device->bands[band];
        struct ieee80211_channel *chan = &device->channels[i];
        chan->center_freq = nvm->frequency;
        chan->hw_value = i;
        if (!sband->channels) {
            int first = band == NL80211_BAND_2GHZ ? 0 : 4;
            sband->channels = chan;
            sband->bitrates = rates + first;
            sband->n_bitrates = ARRAY_SIZE(rates) - first;
            wiphy->bands[band] = sband;
        }
        ++sband->n_channels;
    }
    iwl9000_update_channels(device);
    int rc = wiphy_register(wiphy);
    if (rc) { wiphy_free(wiphy); return rc; }
    device->wdev.wiphy = wiphy;
    device->wdev.netdev = device->netdev;
    device->wdev.iftype = NL80211_IFTYPE_STATION;
    device->netdev->ieee80211_ptr = &device->wdev;
    return 0;
}
