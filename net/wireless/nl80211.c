/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_interface.h>
#include <net/net_namespace.h>
#include "core.h"
#include <reliefnt/sched.h>
#include <linux/user_namespace.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include "../socket/netlink_internal.h"

#include <linux/array_size.h>

#define NL80211_VERSION 1
struct wlan_nl_request {
    u32 ifindex, phy, iftype, scan_flags, frequency, frequency_hint;
    u64 wdev;
    u16 reason;
    struct cfg80211_connect_params connect;
    struct nl80211_sta_flag_update station_flags;
    const struct nlattr *scan_frequencies, *scan_ssids;
    bool has_phy, socket_owner, has_station_flags, has_mac;
};

/** @brief Begin a wireless control reply or kernel event.
 * @param b Reply builder. @param seq Linux message sequence.
 * @param flags Reply flags. @param command Wireless command. @return Zero or -ENOBUFS.
 */
static int wlan_reply(struct nl_builder *b, uint32_t seq, uint16_t flags, uint8_t command)
{
    struct genlmsghdr *header = nl_begin(b, NL80211_FAMILY, flags, seq, sizeof(*header));
    if (!header) return -ENOBUFS;
    *header = (struct genlmsghdr){.cmd = command, .version = NL80211_VERSION};
    return 0;
}

/** @copydoc nl80211_is_dump */
bool nl80211_is_dump(const struct nlmsghdr *h)
{
    return h->nlmsg_type == NL80211_FAMILY && (h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
}

/** @copydoc nl80211_family */
int nl80211_family(struct nl_builder *b, const struct nlmsghdr *h, bool dump)
{
    uint32_t start = b->used;
    struct genlmsghdr *reply = nl_begin(b, GENL_ID_CTRL, dump ? NLM_F_MULTI : 0,
                                       h->nlmsg_seq, sizeof(*reply));
    if (!reply) return -ENOBUFS;
    *reply = (struct genlmsghdr){.cmd = CTRL_CMD_NEWFAMILY, .version = 2};
    const uint16_t id = NL80211_FAMILY;
    const uint32_t version = NL80211_VERSION, zero = 0, max_attr = NL80211_ATTR_MAX;
    const struct {
        struct nlattr entry, id;
        uint32_t group;
        struct nlattr name;
        char value[8];
    } groups[] = {
        {{24, 1}, {8, CTRL_ATTR_MCAST_GRP_ID}, NL80211_SCAN_GROUP,
         {9, CTRL_ATTR_MCAST_GRP_NAME}, "scan"},
        {{24, 2}, {8, CTRL_ATTR_MCAST_GRP_ID}, NL80211_MLME_GROUP,
         {9, CTRL_ATTR_MCAST_GRP_NAME}, "mlme"},
        {{24, 3}, {8, CTRL_ATTR_MCAST_GRP_ID}, NL80211_CONFIG_GROUP,
         {11, CTRL_ATTR_MCAST_GRP_NAME}, "config"},
    };
    int rc = nl_attr(b, start, CTRL_ATTR_FAMILY_NAME, NL80211_GENL_NAME, sizeof(NL80211_GENL_NAME));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_FAMILY_ID, &id, sizeof(id));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_VERSION, &version, sizeof(version));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_HDRSIZE, &zero, sizeof(zero));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_MAXATTR, &max_attr, sizeof(max_attr));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_MCAST_GROUPS, groups, sizeof(groups));
    return rc;
}

/* Count and validate every nested item before allocating a scan request.
 * The flexible channel array, SSIDs and IEs have the request's lifetime. */
static int scan_list(const struct nlattr *list, struct cfg80211_scan_request *scan,
                     struct wiphy *wiphy, bool frequencies)
{
    const u8 *data = (const void *)(list + 1);
    u32 left = list->nla_len - NLA_HDRLEN;
    int count = 0;
    while (left) {
        const struct nlattr *item = (const void *)data;
        if (left < NLA_HDRLEN || item->nla_len < NLA_HDRLEN || item->nla_len > left) return -EINVAL;
        u32 size = item->nla_len - NLA_HDRLEN;
        if (frequencies) {
            if (size != sizeof(u32)) return -EINVAL;
            u32 freq;
            memcpy(&freq, item + 1, sizeof(freq));
            if (freq > UINT32_MAX / 1000) return -EINVAL;
            struct ieee80211_channel *chan = ieee80211_get_channel(wiphy, freq);
            if (!chan || (chan->flags & IEEE80211_CHAN_DISABLED)) return -EINVAL;
            if (scan) scan->channels[count] = chan;
        } else {
            if (size > IEEE80211_MAX_SSID_LEN || count >= wiphy->max_scan_ssids) return -EINVAL;
            if (scan) {
                scan->ssids[count].ssid_len = size;
                memcpy(scan->ssids[count].ssid, item + 1, size);
            }
        }
        ++count;
        u32 step = NLA_ALIGN(item->nla_len);
        if (step >= left) break;
        left -= step;
        data += step;
    }
    return count;
}

static int nl80211_trigger_scan(struct wireless_dev *wdev, const struct wlan_nl_request *request)
{
    struct wiphy *wiphy = wdev->wiphy;
    if (request->scan_flags & ~(NL80211_SCAN_FLAG_FLUSH | NL80211_SCAN_FLAG_COLOCATED_6GHZ))
        return -EOPNOTSUPP;
    if ((request->scan_flags & NL80211_SCAN_FLAG_COLOCATED_6GHZ) &&
        wiphy->bands[NL80211_BAND_6GHZ]) return -EOPNOTSUPP;
    if (request->connect.ie_len > wiphy->max_scan_ie_len) return -EINVAL;
    int n_ssids = request->scan_ssids ? scan_list(request->scan_ssids, NULL, wiphy, false) : 0;
    if (n_ssids < 0) return n_ssids;
    int n_channels = 0;
    if (request->scan_frequencies) {
        n_channels = scan_list(request->scan_frequencies, NULL, wiphy, true);
    } else {
        for (int i = 0; i < NUM_NL80211_BANDS; ++i)
            if (wiphy->bands[i]) n_channels += wiphy->bands[i]->n_channels;
    }
    if (n_channels <= 0) return -EINVAL;
    size_t size = sizeof(struct cfg80211_scan_request) +
        n_channels * sizeof(struct ieee80211_channel *) + n_ssids * sizeof(struct cfg80211_ssid) +
        request->connect.ie_len;
    struct cfg80211_scan_request *scan = kzalloc(size, GFP_KERNEL);
    if (!scan) return -ENOMEM;
    if (request->scan_frequencies) {
        scan->n_channels = n_channels;
        scan_list(request->scan_frequencies, scan, wiphy, true);
    }
    for (int i = 0; i < NUM_NL80211_BANDS; ++i) {
        struct ieee80211_supported_band *band = wiphy->bands[i];
        if (!band) continue;
        scan->rates[i] = band->n_bitrates == 32 ? UINT32_MAX : BIT(band->n_bitrates) - 1;
        if (request->scan_frequencies) continue;
        for (int j = 0; j < band->n_channels; ++j)
            if (!(band->channels[j].flags & IEEE80211_CHAN_DISABLED))
                scan->channels[scan->n_channels++] = &band->channels[j];
    }
    scan->flags = request->scan_flags;
    struct cfg80211_ssid *ssids = (void *)&scan->channels[n_channels];
    if (n_ssids) {
        scan->ssids = ssids;
        scan->n_ssids = n_ssids;
        scan_list(request->scan_ssids, scan, wiphy, false);
    }
    if (request->connect.ie_len) {
        scan->ie_len = request->connect.ie_len;
        scan->ie = memcpy(ssids + n_ssids, request->connect.ie, scan->ie_len);
    }
    memset(scan->bssid, 0xff, ETH_ALEN);
    if (request->connect.bssid) memcpy(scan->bssid, request->connect.bssid, ETH_ALEN);
    int rc = cfg80211_scan(wdev, scan);
    if (rc) kfree(scan);
    return rc;
}

/** @brief Import one checked Linux station attribute into its bounded representation.
 * @param request Owned parsed request. @param type Linux attribute.
 * @param value Borrowed value bytes. @param length Value length. @return Zero or negative errno.
 */
static int wlan_parse_attr(struct wlan_nl_request *request, uint16_t type, const void *value,
                           uint32_t length)
{
    void *scalar;
    uint32_t size;
    struct cfg80211_connect_params *sme = &request->connect;
    switch (type) {
    case NL80211_ATTR_IFINDEX:
        scalar = &request->ifindex; size = sizeof(request->ifindex); break;
    case NL80211_ATTR_WIPHY:
        request->has_phy = true;
        scalar = &request->phy; size = sizeof(request->phy); break;
    case NL80211_ATTR_IFTYPE:
        scalar = &request->iftype; size = sizeof(request->iftype); break;
    case NL80211_ATTR_SCAN_FLAGS:
        scalar = &request->scan_flags; size = sizeof(request->scan_flags); break;
    case NL80211_ATTR_SOCKET_OWNER:
        if (length) return -EINVAL;
        request->socket_owner = true;
        return 0;
    case NL80211_ATTR_CONTROL_PORT:
        if (length) return -EINVAL;
        sme->crypto.control_port = true;
        return 0;
    case NL80211_ATTR_PRIVACY:
        if (length) return -EINVAL;
        sme->privacy = true;
        return 0;
    case NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT:
        if (length) return -EINVAL;
        sme->crypto.control_port_no_encrypt = true;
        return 0;
    case NL80211_ATTR_EXTERNAL_AUTH_SUPPORT:
        if (length) return -EINVAL;
        sme->flags |= CONNECT_REQ_EXTERNAL_AUTH_SUPPORT;
        return 0;
    case NL80211_ATTR_SAE_PWE:
        if (length != 1 || *(const u8 *)value > NL80211_SAE_PWE_BOTH) return -EINVAL;
        sme->crypto.sae_pwe = *(const u8 *)value;
        return 0;
    case NL80211_ATTR_WPA_VERSIONS:
        scalar = &sme->crypto.wpa_versions; size = sizeof(u32); break;
    case NL80211_ATTR_CIPHER_SUITES_PAIRWISE:
        if (length % sizeof(u32) || length > sizeof(sme->crypto.ciphers_pairwise)) return -EINVAL;
        sme->crypto.n_ciphers_pairwise = length / sizeof(u32);
        memcpy(sme->crypto.ciphers_pairwise, value, length);
        return 0;
    case NL80211_ATTR_CIPHER_SUITE_GROUP:
        scalar = &sme->crypto.cipher_group; size = sizeof(u32); break;
    case NL80211_ATTR_AKM_SUITES:
        if (length % sizeof(u32) || length > sizeof(sme->crypto.akm_suites)) return -EINVAL;
        sme->crypto.n_akm_suites = length / sizeof(u32);
        memcpy(sme->crypto.akm_suites, value, length);
        return 0;
    case NL80211_ATTR_USE_MFP:
        scalar = &sme->mfp; size = sizeof(u32); break;
    case NL80211_ATTR_STA_FLAGS2:
        if (length != sizeof(request->station_flags)) return -EINVAL;
        request->has_station_flags = true;
        scalar = &request->station_flags; size = sizeof(request->station_flags); break;
    case NL80211_ATTR_DISABLE_HT:
        sme->flags |= ASSOC_REQ_DISABLE_HT;
        return length ? -EINVAL : 0;
    case NL80211_ATTR_DISABLE_VHT:
        sme->flags |= ASSOC_REQ_DISABLE_VHT;
        return length ? -EINVAL : 0;
    case NL80211_ATTR_MLO_SUPPORT:
        return length ? -EINVAL : 0;
    case NL80211_ATTR_CONTROL_PORT_ETHERTYPE: {
        uint16_t protocol;
        if (length != sizeof(protocol)) return -EINVAL;
        memcpy(&protocol, value, sizeof(protocol));
        return protocol == 0x888e ? 0 : -EOPNOTSUPP;
    }
    case NL80211_ATTR_MAC_HINT:
        sme->bssid_hint = value;
        return length == ETH_ALEN ? 0 : -EINVAL;
    case NL80211_ATTR_WIPHY_FREQ_HINT:
        scalar = &request->frequency_hint; size = sizeof(u32); break;
    case NL80211_ATTR_HT_CAPABILITY:
    case NL80211_ATTR_HT_CAPABILITY_MASK:
        /* The advertised legacy-only station has no HT/VHT bits to override. */
        return length == 26 ? 0 : -EINVAL;
    case NL80211_ATTR_VHT_CAPABILITY:
    case NL80211_ATTR_VHT_CAPABILITY_MASK:
        return length == 12 ? 0 : -EINVAL;
    case NL80211_ATTR_IE:
        if (length > IEEE80211_MAX_DATA_LEN) return -EMSGSIZE;
        sme->ie_len = length;
        sme->ie = value;
        return 0;
    case NL80211_ATTR_WDEV:
        scalar = &request->wdev; size = sizeof(request->wdev); break;
    case NL80211_ATTR_WIPHY_FREQ:
        scalar = &request->frequency; size = sizeof(u32); break;
    case NL80211_ATTR_MAC:
    case NL80211_ATTR_BSSID:
        if (sme->bssid || length != ETH_ALEN) return -EINVAL;
        request->has_mac = type == NL80211_ATTR_MAC;
        sme->bssid = value;
        return 0;
    case NL80211_ATTR_REASON_CODE:
        scalar = &request->reason; size = sizeof(request->reason); break;
    case NL80211_ATTR_SSID:
        if (!length || length > IEEE80211_MAX_SSID_LEN) return -EINVAL;
        sme->ssid_len = length;
        sme->ssid = value;
        return 0;
    case NL80211_ATTR_SPLIT_WIPHY_DUMP:
        return length ? -EINVAL : 0;
    case NL80211_ATTR_SCAN_SSIDS:
        request->scan_ssids = (const struct nlattr *)value - 1;
        return 0;
    case NL80211_ATTR_SCAN_FREQUENCIES:
        request->scan_frequencies = (const struct nlattr *)value - 1;
        return 0;
    case NL80211_ATTR_AUTH_TYPE: {
        uint32_t option;
        if (length != sizeof(option)) return -EINVAL;
        memcpy(&option, value, sizeof(option));
        sme->auth_type = option;
        return option == NL80211_AUTHTYPE_OPEN_SYSTEM || option == NL80211_AUTHTYPE_AUTOMATIC ||
               option == NL80211_AUTHTYPE_SAE ?
               0 : -EOPNOTSUPP;
    }
    default:
        return -EOPNOTSUPP;
    }
    if (length != size) return -EINVAL;
    memcpy(scalar, value, size);
    return 0;
}

/** @brief Decode checked station attributes, including idempotent owner flags.
 * @param h Checked netlink framing. @param request Zero-initialized destination.
 * @return Zero or a negative Linux errno.
 */
static int wlan_parse(const struct nlmsghdr *h, struct wlan_nl_request *request,
                      struct netlink_ext_ack *extack)
{
    uint32_t offset = NLMSG_HDRLEN + GENL_HDRLEN;
    uint64_t seen[NL80211_ATTR_MAX / 64 + 1] = {0};
    while (offset < h->nlmsg_len) {
        uint32_t remaining = h->nlmsg_len - offset;
        if (remaining < NLA_HDRLEN) return -EINVAL;
        const struct nlattr *attr = (const void *)((const uint8_t *)h + offset);
        uint16_t type = attr->nla_type & NLA_TYPE_MASK;
        NL_SET_BAD_ATTR(extack, attr);
        if (attr->nla_len < NLA_HDRLEN || attr->nla_len > remaining) return -EINVAL;
        if (type > NL80211_ATTR_MAX) return -EOPNOTSUPP;
        uint64_t bit = 1ULL << (type % 64);
        if ((seen[type / 64] & bit) && type != NL80211_ATTR_SOCKET_OWNER) return -EINVAL;
        seen[type / 64] |= bit;
        int rc = wlan_parse_attr(request, type, (const uint8_t *)attr + NLA_HDRLEN,
                                 attr->nla_len - NLA_HDRLEN);
        if (rc) return rc;
        NL_SET_BAD_ATTR(extack, NULL);
        uint32_t aligned = NLA_ALIGN(attr->nla_len);
        offset += aligned < remaining ? aligned : remaining;
    }
    return 0;
}

/** @brief Append the station identity used by interface, BSS and station replies.
 * @param b Reply builder. @param start Message offset. @param iface Live station.
 * @return Zero or -ENOBUFS.
 */
static int wlan_identity(struct nl_builder *b, uint32_t start, const struct net_interface *iface)
{
    uint64_t wdev = wdev_id(iface->wlan);
    u32 phy = get_wiphy_idx(iface->wlan->wiphy);
    int rc = nl_attr(b, start, NL80211_ATTR_WIPHY, &phy, sizeof(phy));
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_IFINDEX, &iface->index, sizeof(iface->index));
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_WDEV, &wdev, sizeof(wdev));
    return rc;
}

/** @brief Encode one managed station interface.
 * @param b Reply builder. @param h Original request. @param iface Live station.
 * @return Zero or -ENOBUFS.
 */
static int wlan_interface(struct nl_builder *b, const struct nlmsghdr *h,
                          const struct net_interface *iface)
{
    uint32_t start = b->used;
    uint32_t iftype = iface->wlan->iftype;
    int rc = wlan_reply(b, h->nlmsg_seq, nl80211_is_dump(h) ? NLM_F_MULTI : 0,
                        NL80211_CMD_NEW_INTERFACE);
    if (!rc) rc = wlan_identity(b, start, iface);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_IFNAME, iface->name,
                          (uint32_t)strlen(iface->name) + 1u);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_IFTYPE, &iftype, sizeof(iftype));
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_MAC, net_interface_mac(b->net_ns, iface->index), 6);
    if (!rc && iface->wlan->connected)
        rc = nl_attr(b, start, NL80211_ATTR_WIPHY_FREQ, &cfg80211_current_bss(iface->wlan)->channel->center_freq,
                     sizeof(uint32_t));
    return rc;
}

/** @brief Describe one station radio using Linux's unflagged legacy band nesting.
 * @param b Reply builder. @param h Original request. @param iface Live station.
 * @return Zero or -ENOBUFS.
 */
static int wlan_radio(struct nl_builder *b, const struct nlmsghdr *h,
                      const struct net_interface *iface)
{
    struct wiphy *wiphy = iface->wlan->wiphy;
    const struct cfg80211_ops *ops = wiphy_to_rdev(wiphy)->ops;
    const char *name = wiphy_name(wiphy);
    u32 index = get_wiphy_idx(wiphy);
    u32 start = b->used;
    int rc = wlan_reply(b, h->nlmsg_seq, nl80211_is_dump(h) ? NLM_F_MULTI : 0,
                        NL80211_CMD_NEW_WIPHY);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_WIPHY, &index, sizeof(index));
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_WIPHY_NAME, name, strlen(name) + 1);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_MAX_NUM_SCAN_SSIDS, &wiphy->max_scan_ssids, 1);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_MAX_SCAN_IE_LEN, &wiphy->max_scan_ie_len, 2);
    u32 nest = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_SUPPORTED_IFTYPES, NULL, 0);
    for (u32 i = 1; !rc && i < NUM_NL80211_IFTYPES; ++i)
        if (wiphy->interface_modes & BIT(i)) rc = nl_attr(b, start, i, NULL, 0);
    if (!rc) nl_nest_end(b, nest);

    const u32 commands[] = {
        NL80211_CMD_GET_INTERFACE, NL80211_CMD_SET_INTERFACE,
        NL80211_CMD_GET_STATION, NL80211_CMD_SET_STATION,
        ops->scan ? NL80211_CMD_TRIGGER_SCAN : 0,
        ops->abort_scan ? NL80211_CMD_ABORT_SCAN : 0,
        NL80211_CMD_GET_SCAN,
        ops->connect ? NL80211_CMD_CONNECT : 0,
        ops->disconnect ? NL80211_CMD_DISCONNECT : 0,
        ops->add_key && wiphy->n_cipher_suites ? NL80211_CMD_NEW_KEY : 0,
        ops->del_key && wiphy->n_cipher_suites ? NL80211_CMD_DEL_KEY : 0,
        wiphy->n_cipher_suites && (ops->set_default_key || ops->set_default_mgmt_key) ? NL80211_CMD_SET_KEY : 0,
        ops->mgmt_tx ? NL80211_CMD_REGISTER_FRAME : 0,
        ops->mgmt_tx ? NL80211_CMD_FRAME : 0,
        ops->external_auth && (wiphy->features & NL80211_FEATURE_SAE) ? NL80211_CMD_EXTERNAL_AUTH : 0,
    };
    nest = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_SUPPORTED_COMMANDS, NULL, 0);
    for (unsigned int i = 0, pos = 1; !rc && i < ARRAY_SIZE(commands); ++i)
        if (commands[i]) rc = nl_attr(b, start, pos++, &commands[i], sizeof(u32));
    if (!rc) nl_nest_end(b, nest);
    if (!rc && wiphy->n_cipher_suites)
        rc = nl_attr(b, start, NL80211_ATTR_CIPHER_SUITES, wiphy->cipher_suites,
                     wiphy->n_cipher_suites * sizeof(u32));
    if (!rc && wiphy->n_akm_suites)
        rc = nl_attr(b, start, NL80211_ATTR_AKM_SUITES, wiphy->akm_suites,
                     wiphy->n_akm_suites * sizeof(u32));
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_FEATURE_FLAGS, &wiphy->features, sizeof(u32));
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_EXT_FEATURES, wiphy->ext_features,
                          sizeof(wiphy->ext_features));
    u32 bands = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_WIPHY_BANDS, NULL, 0);
    for (unsigned band = 0; !rc && band < NUM_NL80211_BANDS; ++band) {
        const struct ieee80211_supported_band *sband = wiphy->bands[band];
        if (!sband) continue;
        u32 band_nest = b->used;
        rc = nl_attr(b, start, band, NULL, 0);
        u32 freqs = b->used;
        if (!rc) rc = nl_attr(b, start, NL80211_BAND_ATTR_FREQS, NULL, 0);
        for (int i = 0; !rc && i < sband->n_channels; ++i) {
            const struct ieee80211_channel *chan = &sband->channels[i];
            u32 frequency = b->used;
            rc = nl_attr(b, start, i, NULL, 0);
            if (!rc) rc = nl_attr(b, start, NL80211_FREQUENCY_ATTR_FREQ, &chan->center_freq, sizeof(u32));
            if (!rc && (chan->flags & IEEE80211_CHAN_DISABLED))
                rc = nl_attr(b, start, NL80211_FREQUENCY_ATTR_DISABLED, NULL, 0);
            if (!rc && (chan->flags & IEEE80211_CHAN_NO_IR))
                rc = nl_attr(b, start, NL80211_FREQUENCY_ATTR_NO_IR, NULL, 0);
            if (!rc && (chan->flags & IEEE80211_CHAN_RADAR))
                rc = nl_attr(b, start, NL80211_FREQUENCY_ATTR_RADAR, NULL, 0);
            if (!rc) nl_nest_end(b, frequency);
        }
        if (!rc) nl_nest_end(b, freqs);
        u32 rates = b->used;
        if (!rc) rc = nl_attr(b, start, NL80211_BAND_ATTR_RATES, NULL, 0);
        for (int i = 0; !rc && i < sband->n_bitrates; ++i) {
            u32 rate = b->used, bitrate = sband->bitrates[i].bitrate;
            rc = nl_attr(b, start, i, NULL, 0);
            if (!rc) rc = nl_attr(b, start, NL80211_BITRATE_ATTR_RATE, &bitrate, sizeof(bitrate));
            if (!rc) nl_nest_end(b, rate);
        }
        if (!rc) nl_nest_end(b, rates);
        if (!rc) nl_nest_end(b, band_nest);
    }
    if (!rc) nl_nest_end(b, bands);
    return rc;
}

/** @brief Encode one BSS in a scan dump.
 * @param b Reply builder. @param h Original request. @param iface Live station.
 * @param entry Verified scan result. @return Zero or -ENOBUFS.
 */
static int wlan_bss(struct nl_builder *b, const struct nlmsghdr *h,
                    const struct net_interface *iface, const struct cfg80211_bss *entry)
{
    const struct cfg80211_internal_bss *bss =
        container_of(entry, struct cfg80211_internal_bss, pub);
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(iface->wlan->wiphy);
    uint32_t start = b->used;
    int rc = wlan_reply(b, h->nlmsg_seq, NLM_F_MULTI, NL80211_CMD_NEW_SCAN_RESULTS);
    if (!rc) rc = wlan_identity(b, start, iface);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_GENERATION, &rdev->bss_generation, sizeof(uint32_t));
    uint32_t nest = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_BSS, NULL, 0);
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_BSSID, entry->bssid, ETH_ALEN);
    rcu_read_lock();
    if (!rc && rcu_access_pointer(entry->proberesp_ies))
        rc = nl_attr(b, start, NL80211_BSS_PRESP_DATA, NULL, 0);
    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->ies);
    if (!rc && ies) rc = nl_attr(b, start, NL80211_BSS_TSF, &ies->tsf, sizeof(u64));
    if (!rc && ies && ies->len)
        rc = nl_attr(b, start, NL80211_BSS_INFORMATION_ELEMENTS, ies->data, ies->len);
    const struct cfg80211_bss_ies *beacon = rcu_dereference(entry->beacon_ies);
    if (!rc && beacon && beacon->from_beacon) {
        rc = nl_attr(b, start, NL80211_BSS_BEACON_TSF, &beacon->tsf, sizeof(u64));
        if (!rc && beacon->len)
            rc = nl_attr(b, start, NL80211_BSS_BEACON_IES, beacon->data, beacon->len);
    }
    rcu_read_unlock();
    if (!rc && entry->beacon_interval)
        rc = nl_attr(b, start, NL80211_BSS_BEACON_INTERVAL, &entry->beacon_interval, sizeof(u16));
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_CAPABILITY, &entry->capability, sizeof(u16));
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_FREQUENCY, &entry->channel->center_freq, sizeof(u32));
    u32 offset = entry->channel->freq_offset;
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_FREQUENCY_OFFSET, &offset, sizeof(offset));
    u32 age = jiffies_to_msecs(jiffies - bss->ts);
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_SEEN_MS_AGO, &age, sizeof(age));
    if (!rc && bss->parent_tsf) {
        rc = nl_attr(b, start, NL80211_BSS_PARENT_TSF, &bss->parent_tsf, sizeof(u64));
        if (!rc) rc = nl_attr(b, start, NL80211_BSS_PARENT_BSSID, bss->parent_bssid, ETH_ALEN);
    }
    if (!rc && bss->ts_boottime)
        rc = nl_attr(b, start, NL80211_BSS_LAST_SEEN_BOOTTIME, &bss->ts_boottime, sizeof(u64));
    if (!rc && entry->chains) {
        u32 signal = b->used;
        rc = nl_attr(b, start, NL80211_BSS_CHAIN_SIGNAL, NULL, 0);
        for (unsigned int i = 0; !rc && i < IEEE80211_MAX_CHAINS; ++i)
            if (entry->chains & BIT(i)) rc = nl_attr(b, start, i, &entry->chain_signal[i], 1);
        if (!rc) nl_nest_end(b, signal);
    }
    if (!rc && rdev->wiphy.signal_type == CFG80211_SIGNAL_TYPE_MBM)
        rc = nl_attr(b, start, NL80211_BSS_SIGNAL_MBM, &entry->signal, sizeof(s32));
    if (!rc && rdev->wiphy.signal_type == CFG80211_SIGNAL_TYPE_UNSPEC) {
        u8 signal = entry->signal;
        rc = nl_attr(b, start, NL80211_BSS_SIGNAL_UNSPEC, &signal, sizeof(signal));
    }
    if (!rc && cfg80211_current_bss(iface->wlan) == entry) {
        u32 status = NL80211_BSS_STATUS_ASSOCIATED;
        rc = nl_attr(b, start, NL80211_BSS_STATUS, &status, sizeof(status));
    }
    u32 use_for = entry->use_for;
    u64 reasons = entry->cannot_use_reasons;
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_USE_FOR, &use_for, sizeof(use_for));
    if (!rc && reasons)
        rc = nl_attr(b, start, NL80211_BSS_CANNOT_USE_REASONS, &reasons, sizeof(reasons));
    if (!rc) nl_nest_end(b, nest);
    return rc;
}

/** @brief Encode the associated peer and per-interface traffic counters.
 * @param b Reply builder. @param h Original request. @param iface Associated station.
 * @return Zero or -ENOBUFS.
 */
static int wlan_peer(struct nl_builder *b, const struct nlmsghdr *h,
                     const struct net_interface *iface)
{
    struct net_proc_counters counters;
    net_interface_counters(b->net_ns, iface->index, &counters);
    const uint32_t rx_packets = (uint32_t)counters.rx_packets, tx_packets = (uint32_t)counters.tx_packets;
    int32_t dbm = cfg80211_current_bss(iface->wlan)->signal / 100;
    int8_t signal = dbm < INT8_MIN ? INT8_MIN : dbm > INT8_MAX ? INT8_MAX : (int8_t)dbm;
    uint32_t start = b->used;
    int rc = wlan_reply(b, h->nlmsg_seq, nl80211_is_dump(h) ? NLM_F_MULTI : 0,
                        NL80211_CMD_NEW_STATION);
    if (!rc) rc = wlan_identity(b, start, iface);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_MAC, cfg80211_current_bss(iface->wlan)->bssid, 6);
    uint32_t nest = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_STA_INFO | NLA_F_NESTED, NULL, 0);
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_RX_BYTES64, &counters.rx_bytes, sizeof(uint64_t));
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_TX_BYTES64, &counters.tx_bytes, sizeof(uint64_t));
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_RX_PACKETS, &rx_packets, sizeof(rx_packets));
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_TX_PACKETS, &tx_packets, sizeof(tx_packets));
    const struct nl80211_sta_flag_update flags = {
        .mask = BIT(NL80211_STA_FLAG_AUTHORIZED),
        .set = !netif_dormant(iface->wlan->netdev) ? BIT(NL80211_STA_FLAG_AUTHORIZED) : 0,
    };
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_STA_FLAGS, &flags, sizeof(flags));
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_SIGNAL, &signal, sizeof(signal));
    if (!rc) nl_nest_end(b, nest);
    return rc;
}

/** @brief Test explicit interface or radio selectors against a discovered station.
 * @param iface Borrowed interface. @param request Parsed selectors. @return True on match.
 */
static bool wlan_selected(const struct net_interface *iface, const struct wlan_nl_request *request)
{
    return iface && iface->wlan && (!request->ifindex || request->ifindex == iface->index) &&
           (!request->has_phy || request->phy == (u32)get_wiphy_idx(iface->wlan->wiphy)) &&
           (!request->wdev || request->wdev == wdev_id(iface->wlan));
}

/** @brief Answer a single-device query or dump all matching station interfaces/radios.
 * @param b Reply builder. @param h Original request. @param request Device selectors.
 * @param radio True for a wiphy query. @return Zero or negative errno.
 */
static int wlan_devices(struct nl_builder *b, const struct nlmsghdr *h,
                        const struct wlan_nl_request *request, bool radio)
{
    bool dump = nl80211_is_dump(h);
    if (!dump && !request->ifindex && !request->has_phy && !request->wdev) return -EINVAL;
    for (uint32_t index = net_interface_next(b->net_ns, 0); index;
         index = net_interface_next(b->net_ns, index)) {
        struct net_interface *iface = net_interface_get(b->net_ns, index);
        if (!wlan_selected(iface, request)) continue;
        if (radio && dump && !request->ifindex && !request->wdev &&
            iface->wlan->list.prev != &iface->wlan->wiphy->wdev_list) continue;
        int rc = radio ? wlan_radio(b, h, iface) : wlan_interface(b, h, iface);
        if (rc || !dump) return rc;
    }
    return dump ? nl_done(b, h->nlmsg_seq) : -ENODEV;
}

struct net_interface *nl80211_get_interface(struct net *net, u32 ifindex, u64 id,
                                           bool has_phy, u32 phy)
{
    if (!ifindex && !id) return NULL;
    struct wlan_nl_request selector = {
        .ifindex = ifindex, .wdev = id, .has_phy = has_phy, .phy = phy,
    };
    if (ifindex) {
        struct net_interface *iface = net_interface_get(net, ifindex);
        return wlan_selected(iface, &selector) ? iface : NULL;
    }
    for (u32 i = net_interface_next(net, 0); i; i = net_interface_next(net, i)) {
        struct net_interface *iface = net_interface_get(net, i);
        if (wlan_selected(iface, &selector)) return iface;
    }
    return NULL;
}

static int nl80211_dump_scan(struct nl_builder *b, const struct nlmsghdr *h,
                              struct net_interface *iface)
{
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(iface->wlan->wiphy);
    cfg80211_bss_expire(rdev);
    unsigned long flags;
    spin_lock_irqsave(&rdev->bss_lock, flags);
    u32 count = rdev->bss_entries;
    if (!count) {
        spin_unlock_irqrestore(&rdev->bss_lock, flags);
        return nl_done(b, h->nlmsg_seq);
    }
    struct cfg80211_bss **items = kmalloc_array(count, sizeof(*items), GFP_ATOMIC);
    if (!items) {
        spin_unlock_irqrestore(&rdev->bss_lock, flags);
        return -ENOMEM;
    }
    struct cfg80211_internal_bss *entry;
    u32 i = 0;
    list_for_each_entry(entry, &rdev->bss_list, list) {
        cfg80211_ref_bss(&rdev->wiphy, &entry->pub);
        items[i++] = &entry->pub;
    }
    spin_unlock_irqrestore(&rdev->bss_lock, flags);
    int rc = 0;
    for (i = 0; i < count; ++i) {
        if (!rc) {
            u32 start = b->used;
            rc = wlan_bss(b, h, iface, items[i]);
            if (rc == -ENOBUFS && start) {
                b->used = start;
                rc = nl_next_datagram(b);
                if (!rc) rc = wlan_bss(b, h, iface, items[i]);
            }
        }
        cfg80211_put_bss(&rdev->wiphy, items[i]);
    }
    kfree(items);
    return rc ? rc : nl_done(b, h->nlmsg_seq);
}

static int nl80211_set(struct nl_builder *b, u8 cmd, struct wireless_dev *wdev,
                        struct wlan_nl_request *request)
{
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
    struct cfg80211_connect_params *sme = &request->connect;
    if (cmd == NL80211_CMD_SET_INTERFACE)
        return request->iftype == wdev->iftype ? 0 : -EOPNOTSUPP;
    if (!netif_running(wdev->netdev)) return -ENETDOWN;
    switch (cmd) {
    case NL80211_CMD_SET_STATION:
        if (!request->has_mac || !request->has_station_flags ||
            (request->station_flags.set & ~request->station_flags.mask)) return -EINVAL;
        if (request->station_flags.mask & ~BIT(NL80211_STA_FLAG_AUTHORIZED)) return -EOPNOTSUPP;
        return cfg80211_change_station(wdev, sme->bssid, request->station_flags.mask ?
            (request->station_flags.set & BIT(NL80211_STA_FLAG_AUTHORIZED)) != 0 :
            !netif_dormant(wdev->netdev));
    case NL80211_CMD_TRIGGER_SCAN:
        return nl80211_trigger_scan(wdev, request);
    case NL80211_CMD_ABORT_SCAN:
        if (!rdev->ops->abort_scan) return -EOPNOTSUPP;
        if (!rdev->scan_req || rdev->scan_req->wdev != wdev || rdev->scan_req->notified)
            return -ENOENT;
        cfg80211_abort_scan(wdev);
        return 0;
    case NL80211_CMD_CONNECT:
        if (sme->crypto.n_akm_suites > wdev->wiphy->max_num_akm_suites ||
            sme->mfp > NL80211_MFP_OPTIONAL || request->frequency > UINT32_MAX / 1000 ||
            request->frequency_hint > UINT32_MAX / 1000) return -EINVAL;
        if (request->frequency) {
            sme->channel = ieee80211_get_channel(wdev->wiphy, request->frequency);
            if (!sme->channel) return -EINVAL;
        }
        if (request->frequency_hint) {
            sme->channel_hint = ieee80211_get_channel(wdev->wiphy, request->frequency_hint);
            if (!sme->channel_hint) return -EINVAL;
        }
        if (sme->mfp == NL80211_MFP_OPTIONAL &&
            !wiphy_ext_feature_isset(wdev->wiphy, NL80211_EXT_FEATURE_MFP_OPTIONAL))
            return -EOPNOTSUPP;
        return cfg80211_connect(wdev, sme, request->socket_owner ? b->port : 0);
    case NL80211_CMD_DISCONNECT:
        if (wdev->conn_owner_nlportid && wdev->conn_owner_nlportid != b->port) return -EPERM;
        return cfg80211_disconnect(wdev, request->reason);
    default:
        return -EOPNOTSUPP;
    }
}

/** @copydoc nl80211_request */
int nl80211_request(struct nl_builder *b, const struct nlmsghdr *h)
{
    const struct genlmsghdr *header = (const void *)(h + 1);
    if (header->cmd == NL80211_CMD_SET_KEY || header->cmd == NL80211_CMD_NEW_KEY ||
        header->cmd == NL80211_CMD_DEL_KEY) return nl80211_key_request(b, h);
    if (header->cmd == NL80211_CMD_REGISTER_FRAME || header->cmd == NL80211_CMD_FRAME ||
        header->cmd == NL80211_CMD_EXTERNAL_AUTH) return nl80211_auth_request(b, h);
    struct wlan_nl_request request = {
        .reason = WLAN_REASON_DEAUTH_LEAVING,
        .connect = {
            .auth_type = NL80211_AUTHTYPE_AUTOMATIC, .bg_scan_period = -1,
            .crypto.control_port_ethertype = __builtin_bswap16(0x888e),
        },
    };
    int rc = wlan_parse(h, &request, b->extack);
    if (rc) return rc;
    bool dump = nl80211_is_dump(h);
    switch (header->cmd) {
    case NL80211_CMD_GET_WIPHY:
    case NL80211_CMD_GET_INTERFACE:
        return wlan_devices(b, h, &request, header->cmd == NL80211_CMD_GET_WIPHY);
    case NL80211_CMD_GET_PROTOCOL_FEATURES: {
        u32 start = b->used, features = 0;
        if (dump) return -EINVAL;
        rc = wlan_reply(b, h->nlmsg_seq, 0, header->cmd);
        return rc ? rc : nl_attr(b, start, NL80211_ATTR_PROTOCOL_FEATURES, &features, sizeof(features));
    }
    default:
        break;
    }
    struct net_interface *iface = nl80211_get_interface(b->net_ns, request.ifindex, request.wdev,
                                                       request.has_phy, request.phy);
    if (!iface) return -ENODEV;
    struct wireless_dev *wdev = iface->wlan;
    if (header->cmd == NL80211_CMD_GET_SCAN)
        return dump ? nl80211_dump_scan(b, h, iface) : -EINVAL;
    if (header->cmd == NL80211_CMD_GET_STATION) {
        if (!dump && !request.has_mac) return -EINVAL;
        if (wdev->connected && (dump || !memcmp(cfg80211_current_bss(wdev)->bssid,
                                                          request.connect.bssid, ETH_ALEN)))
            rc = wlan_peer(b, h, iface);
        else if (!dump) return -ENOENT;
        return !rc && dump ? nl_done(b, h->nlmsg_seq) : rc;
    }
    if (dump) return -EINVAL;
    if (!task_ns_capable(sched_current_task(), b->net_ns ? b->net_ns->user_ns : NULL,
                         CAP_NET_ADMIN)) return -EPERM;
    struct net_device *dev = dev_get_by_index(b->net_ns, iface->index);
    if (!dev) return -ENODEV;
    if (mutex_trylock(&wdev->wiphy->mtx)) {
        rc = nl80211_set(b, header->cmd, wdev, &request);
        wiphy_unlock(wdev->wiphy);
    } else rc = -EBUSY;
    dev_put(dev);
    return rc;
}

/** @copydoc nl80211_event */
int nl80211_event(struct nl_builder *b, const struct net_interface *iface,
                  const struct cfg80211_event *event, u32 *out_group)
{
    u32 start = b->used;
    *out_group = NL80211_MLME_GROUP;
    int rc = wlan_reply(b, 0, 0, event->type);
    if (!rc) rc = wlan_identity(b, start, iface);
    if (rc) return rc;
    switch (event->type) {
    case NL80211_CMD_NEW_SCAN_RESULTS:
    case NL80211_CMD_SCAN_ABORTED:
        *out_group = NL80211_SCAN_GROUP;
        return 0;
    case NL80211_CMD_EXTERNAL_AUTH:
        rc = nl_attr(b, start, NL80211_ATTR_EXTERNAL_AUTH_ACTION, &event->auth.action, sizeof(u32));
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_AKM_SUITES, &event->auth.key_mgmt_suite, sizeof(u32));
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_BSSID, event->auth.bssid, ETH_ALEN);
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_SSID, event->auth.ssid.ssid,
                               event->auth.ssid.ssid_len);
        return rc;
    case NL80211_CMD_FRAME:
        rc = nl_attr(b, start, NL80211_ATTR_WIPHY_FREQ, &event->frequency, sizeof(u32));
        if (!rc && event->sig_dbm)
            rc = nl_attr(b, start, NL80211_ATTR_RX_SIGNAL_DBM, &event->sig_dbm, sizeof(s32));
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_FRAME, event->data, event->ie_len);
        return rc;
    case NL80211_CMD_CONNECT:
        if (is_valid_ether_addr(event->bssid))
            rc = nl_attr(b, start, NL80211_ATTR_MAC, event->bssid, ETH_ALEN);
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_STATUS_CODE, &event->status, sizeof(u16));
        if (!rc && event->ie_len)
            rc = nl_attr(b, start, NL80211_ATTR_RESP_IE, event->data, event->ie_len);
        if (!rc && event->req_ie_len)
            rc = nl_attr(b, start, NL80211_ATTR_REQ_IE, event->data + event->ie_len, event->req_ie_len);
        if (!rc && event->timed_out) {
            rc = nl_attr(b, start, NL80211_ATTR_TIMED_OUT, NULL, 0);
            if (!rc) rc = nl_attr(b, start, NL80211_ATTR_TIMEOUT_REASON, &event->timeout_reason, sizeof(u32));
        }
        return rc;
    case NL80211_CMD_DISCONNECT:
        if (event->reason) rc = nl_attr(b, start, NL80211_ATTR_REASON_CODE, &event->reason, sizeof(u16));
        if (!rc && !event->local) rc = nl_attr(b, start, NL80211_ATTR_DISCONNECTED_BY_AP, NULL, 0);
        if (!rc && event->ie_len) rc = nl_attr(b, start, NL80211_ATTR_IE, event->data, event->ie_len);
        return rc;
    default:
        return -EINVAL;
    }
}
