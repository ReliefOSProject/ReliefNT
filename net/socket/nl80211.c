/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_wlan.h>
#include <reliefnt/sched.h>
#include <reliefnt/user_namespace.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include "netlink_internal.h"

/* Numbers from the Linux nl80211 UAPI. Only the implemented station subset is
 * needed here. Userspace uses the standard Linux header. */
enum wlan_nl_command {
    NL80211_CMD_GET_WIPHY = 1, NL80211_CMD_NEW_WIPHY = 3,
    NL80211_CMD_GET_INTERFACE = 5, NL80211_CMD_SET_INTERFACE = 6,
    NL80211_CMD_NEW_INTERFACE = 7,
    NL80211_CMD_SET_KEY = 10, NL80211_CMD_NEW_KEY = 11, NL80211_CMD_DEL_KEY = 12,
    NL80211_CMD_GET_STATION = 17, NL80211_CMD_SET_STATION = 18,
    NL80211_CMD_NEW_STATION = 19,
    NL80211_CMD_GET_SCAN = 32, NL80211_CMD_TRIGGER_SCAN = 33,
    NL80211_CMD_NEW_SCAN_RESULTS = 34, NL80211_CMD_SCAN_ABORTED = 35,
    NL80211_CMD_CONNECT = 46, NL80211_CMD_DISCONNECT = 48,
    NL80211_CMD_REGISTER_FRAME = 58, NL80211_CMD_FRAME = 59,
    NL80211_CMD_GET_PROTOCOL_FEATURES = 95,
    NL80211_CMD_EXTERNAL_AUTH = 127,
};
enum wlan_nl_attribute {
    NL80211_ATTR_WIPHY = 1, NL80211_ATTR_WIPHY_NAME = 2, NL80211_ATTR_IFINDEX = 3,
    NL80211_ATTR_IFNAME = 4, NL80211_ATTR_IFTYPE = 5, NL80211_ATTR_MAC = 6,
    NL80211_ATTR_STA_INFO = 21, NL80211_ATTR_WIPHY_BANDS = 22,
    NL80211_ATTR_HT_CAPABILITY = 31,
    NL80211_ATTR_SUPPORTED_IFTYPES = 32,
    NL80211_ATTR_WIPHY_FREQ = 38, NL80211_ATTR_IE = 42,
    NL80211_ATTR_MAX_NUM_SCAN_SSIDS = 43,
    NL80211_ATTR_SCAN_FREQUENCIES = 44, NL80211_ATTR_SCAN_SSIDS = 45,
    NL80211_ATTR_GENERATION = 46, NL80211_ATTR_BSS = 47,
    NL80211_ATTR_SUPPORTED_COMMANDS = 50, NL80211_ATTR_FRAME = 51, NL80211_ATTR_SSID = 52,
    NL80211_ATTR_AUTH_TYPE = 53, NL80211_ATTR_REASON_CODE = 54,
    NL80211_ATTR_CIPHER_SUITES = 57,
    NL80211_ATTR_TIMED_OUT = 65, NL80211_ATTR_USE_MFP = 66, NL80211_ATTR_STA_FLAGS2 = 67,
    NL80211_ATTR_CONTROL_PORT = 68,
    NL80211_ATTR_PRIVACY = 70,
    NL80211_ATTR_DISCONNECTED_BY_AP = 71, NL80211_ATTR_STATUS_CODE = 72,
    NL80211_ATTR_CIPHER_SUITES_PAIRWISE = 73, NL80211_ATTR_CIPHER_SUITE_GROUP = 74,
    NL80211_ATTR_WPA_VERSIONS = 75, NL80211_ATTR_AKM_SUITES = 76,
    NL80211_ATTR_REQ_IE = 77, NL80211_ATTR_RESP_IE = 78,
    NL80211_ATTR_CONTROL_PORT_ETHERTYPE = 102,
    NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT = 103,
    NL80211_ATTR_FEATURE_FLAGS = 143,
    NL80211_ATTR_DISABLE_HT = 147, NL80211_ATTR_HT_CAPABILITY_MASK = 148,
    NL80211_ATTR_WDEV = 153, NL80211_ATTR_VHT_CAPABILITY = 157,
    NL80211_ATTR_SCAN_FLAGS = 158,
    NL80211_ATTR_PROTOCOL_FEATURES = 173, NL80211_ATTR_SPLIT_WIPHY_DUMP = 174,
    NL80211_ATTR_DISABLE_VHT = 175, NL80211_ATTR_VHT_CAPABILITY_MASK = 176,
    NL80211_ATTR_EXT_FEATURES = 217,
    NL80211_ATTR_MAC_HINT = 200, NL80211_ATTR_WIPHY_FREQ_HINT = 201,
    NL80211_ATTR_SOCKET_OWNER = 204,
    NL80211_ATTR_BSSID = 245, NL80211_ATTR_TIMEOUT_REASON = 248,
    NL80211_ATTR_EXTERNAL_AUTH_ACTION = 260, NL80211_ATTR_EXTERNAL_AUTH_SUPPORT = 261,
    NL80211_ATTR_SAE_PWE = 298,
    NL80211_ATTR_MLO_SUPPORT = 315,
};
enum wlan_nl_bss_attribute {
    NL80211_BSS_BSSID = 1, NL80211_BSS_FREQUENCY = 2, NL80211_BSS_BEACON_INTERVAL = 4,
    NL80211_BSS_CAPABILITY = 5, NL80211_BSS_INFORMATION_ELEMENTS = 6,
    NL80211_BSS_SIGNAL_MBM = 7, NL80211_BSS_STATUS = 9,
};
enum wlan_nl_station_attribute {
    NL80211_STA_INFO_SIGNAL = 7, NL80211_STA_INFO_RX_PACKETS = 9,
    NL80211_STA_INFO_TX_PACKETS = 10, NL80211_STA_INFO_RX_BYTES64 = 23,
    NL80211_STA_INFO_TX_BYTES64 = 24,
    NL80211_STA_INFO_STA_FLAGS = 17,
};
enum wlan_nl_band_attribute {
    NL80211_BAND_ATTR_FREQS = 1, NL80211_BAND_ATTR_RATES = 2,
};
enum wlan_nl_bitrate_attribute {
    NL80211_BITRATE_ATTR_RATE = 1,
};

#define NL80211_IFTYPE_STATION 2u
#define NL80211_BSS_STATUS_ASSOCIATED 1u
#define NL80211_AUTHTYPE_OPEN_SYSTEM 0u
#define NL80211_AUTHTYPE_AUTOMATIC 10u
#define NL80211_AUTHTYPE_SAE 4u
#define NL80211_VERSION 1u
#define NL80211_SCAN_FLAG_COLOCATED_6GHZ (1u << 14)
#define NL80211_BAND_6GHZ 3u
#define NL80211_STA_FLAG_AUTHORIZED (1u << 1)

struct wlan_nl_request {
    uint32_t ifindex, phy, iftype, scan_flags;
    uint64_t wdev;
    struct net_wlan_request command;
    struct { uint32_t mask, set; } station_flags;
    bool socket_owner, control_port, has_station_flags, has_mac;
};

/** @brief Begin a wireless control reply or kernel event.
 * @param b Reply builder. @param seq Linux message sequence.
 * @param flags Reply flags. @param command Wireless command. @return Zero or -ENOBUFS.
 */
static int wlan_reply(struct nl_builder *b, uint32_t seq, uint16_t flags, uint8_t command)
{
    struct genlmsghdr *header = nl_begin(b, NL80211_FAMILY, flags, seq, sizeof(*header));
    if (!header) return -LINUX_ENOBUFS;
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
    if (!reply) return -LINUX_ENOBUFS;
    *reply = (struct genlmsghdr){.cmd = CTRL_CMD_NEWFAMILY, .version = 2};
    const uint16_t id = NL80211_FAMILY;
    const uint32_t version = NL80211_VERSION, zero = 0, max_attr = NL80211_ATTR_MLO_SUPPORT;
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
    int rc = nl_attr(b, start, CTRL_ATTR_FAMILY_NAME, "nl80211", sizeof("nl80211"));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_FAMILY_ID, &id, sizeof(id));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_VERSION, &version, sizeof(version));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_HDRSIZE, &zero, sizeof(zero));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_MAXATTR, &max_attr, sizeof(max_attr));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_MCAST_GROUPS, groups, sizeof(groups));
    return rc;
}

/** @brief Decode a single wildcard or directed scan list entry.
 * @param type Outer attribute. @param value Borrowed bytes. @param length Attribute size.
 * @param target Destination filter. @return Zero or negative errno.
 */
static int wlan_scan_filter(uint16_t type, const void *value, uint32_t length,
                            struct net_wlan_target *target)
{
    const struct nlattr *entry = value;
    if (length < NLA_HDRLEN || entry->nla_len < NLA_HDRLEN || entry->nla_len > length)
        return -LINUX_EINVAL;
    if ((uint32_t)NLA_ALIGN(entry->nla_len) != length) return -LINUX_EOPNOTSUPP;
    uint32_t size = entry->nla_len - NLA_HDRLEN;
    const uint8_t *bytes = (const uint8_t *)value + NLA_HDRLEN;
    if (type == NL80211_ATTR_SCAN_FREQUENCIES) {
        if (size != sizeof(target->frequency)) return -LINUX_EINVAL;
        __builtin_memcpy(&target->frequency, bytes, sizeof(target->frequency));
        return target->frequency ? 0 : -LINUX_EINVAL;
    }
    if (size > NET_WLAN_SSID_MAX) return -LINUX_EINVAL;
    target->ssid_len = (uint8_t)size;
    __builtin_memcpy(target->ssid, bytes, size);
    return 0;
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
    struct net_wlan_target *target = &request->command.target;
    switch (type) {
    case NL80211_ATTR_IFINDEX:
        scalar = &request->ifindex; size = sizeof(request->ifindex); break;
    case NL80211_ATTR_WIPHY:
        scalar = &request->phy; size = sizeof(request->phy); break;
    case NL80211_ATTR_IFTYPE:
        scalar = &request->iftype; size = sizeof(request->iftype); break;
    case NL80211_ATTR_SCAN_FLAGS:
        scalar = &request->scan_flags; size = sizeof(request->scan_flags); break;
    case NL80211_ATTR_SOCKET_OWNER:
        if (length) return -LINUX_EINVAL;
        request->socket_owner = true;
        return 0;
    case NL80211_ATTR_CONTROL_PORT:
        if (length) return -LINUX_EINVAL;
        request->control_port = true;
        return 0;
    case NL80211_ATTR_PRIVACY:
        if (length) return -LINUX_EINVAL;
        request->command.security.flags |= NET_WLAN_CONNECT_PRIVACY;
        return 0;
    case NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT:
        if (length) return -LINUX_EINVAL;
        request->command.security.flags |= NET_WLAN_CONNECT_CONTROL_PORT_NO_ENCRYPT;
        return 0;
    case NL80211_ATTR_EXTERNAL_AUTH_SUPPORT:
        if (length) return -LINUX_EINVAL;
        request->command.security.flags |= NET_WLAN_CONNECT_EXTERNAL_AUTH;
        return 0;
    case NL80211_ATTR_SAE_PWE:
        return length == 1 && *(const uint8_t *)value >= 1 && *(const uint8_t *)value <= 3 ?
               0 : -LINUX_EINVAL;
    case NL80211_ATTR_WPA_VERSIONS:
        scalar = &request->command.security.wpa_versions; size = sizeof(uint32_t); break;
    case NL80211_ATTR_CIPHER_SUITES_PAIRWISE:
        scalar = &request->command.security.pairwise_cipher; size = sizeof(uint32_t); break;
    case NL80211_ATTR_CIPHER_SUITE_GROUP:
        scalar = &request->command.security.group_cipher; size = sizeof(uint32_t); break;
    case NL80211_ATTR_AKM_SUITES:
        scalar = &request->command.security.akm_suite; size = sizeof(uint32_t); break;
    case NL80211_ATTR_USE_MFP:
        scalar = &request->command.security.mfp; size = sizeof(uint32_t); break;
    case NL80211_ATTR_STA_FLAGS2:
        if (length != sizeof(request->station_flags)) return -LINUX_EINVAL;
        request->has_station_flags = true;
        scalar = &request->station_flags; size = sizeof(request->station_flags); break;
    case NL80211_ATTR_MLO_SUPPORT:
    case NL80211_ATTR_DISABLE_HT:
    case NL80211_ATTR_DISABLE_VHT:
        return length ? -LINUX_EINVAL : 0;
    case NL80211_ATTR_CONTROL_PORT_ETHERTYPE: {
        uint16_t protocol;
        if (length != sizeof(protocol)) return -LINUX_EINVAL;
        __builtin_memcpy(&protocol, value, sizeof(protocol));
        return protocol == 0x888e ? 0 : -LINUX_EOPNOTSUPP;
    }
    case NL80211_ATTR_MAC_HINT:
        return length == 6 ? 0 : -LINUX_EINVAL;
    case NL80211_ATTR_WIPHY_FREQ_HINT:
        return length == sizeof(uint32_t) ? 0 : -LINUX_EINVAL;
    case NL80211_ATTR_HT_CAPABILITY:
    case NL80211_ATTR_HT_CAPABILITY_MASK:
        /* The advertised legacy-only station has no HT/VHT bits to override. */
        return length == 26 ? 0 : -LINUX_EINVAL;
    case NL80211_ATTR_VHT_CAPABILITY:
    case NL80211_ATTR_VHT_CAPABILITY_MASK:
        return length == 12 ? 0 : -LINUX_EINVAL;
    case NL80211_ATTR_IE:
        if (length > NET_WLAN_ASSOC_IE_MAX) return -LINUX_EMSGSIZE;
        request->command.security.ie_length = (uint16_t)length;
        __builtin_memcpy(request->command.security.ies, value, length);
        return 0;
    case NL80211_ATTR_WDEV:
        scalar = &request->wdev; size = sizeof(request->wdev); break;
    case NL80211_ATTR_WIPHY_FREQ:
        scalar = &target->frequency; size = sizeof(target->frequency); break;
    case NL80211_ATTR_MAC:
        request->has_mac = true;
        scalar = target->bssid; size = sizeof(target->bssid); break;
    case NL80211_ATTR_BSSID:
        scalar = target->bssid; size = sizeof(target->bssid); break;
    case NL80211_ATTR_REASON_CODE:
        scalar = &request->command.reason; size = sizeof(request->command.reason); break;
    case NL80211_ATTR_SSID:
        if (!length || length > sizeof(target->ssid)) return -LINUX_EINVAL;
        target->ssid_len = (uint8_t)length;
        __builtin_memcpy(target->ssid, value, length);
        return 0;
    case NL80211_ATTR_SPLIT_WIPHY_DUMP:
        return length ? -LINUX_EINVAL : 0;
    case NL80211_ATTR_SCAN_SSIDS:
    case NL80211_ATTR_SCAN_FREQUENCIES:
        return wlan_scan_filter(type, value, length, target);
    case NL80211_ATTR_AUTH_TYPE: {
        uint32_t option;
        if (length != sizeof(option)) return -LINUX_EINVAL;
        __builtin_memcpy(&option, value, sizeof(option));
        request->command.security.auth_type = option;
        return option == NL80211_AUTHTYPE_OPEN_SYSTEM || option == NL80211_AUTHTYPE_AUTOMATIC ||
               option == NL80211_AUTHTYPE_SAE ?
               0 : -LINUX_EOPNOTSUPP;
    }
    default:
        return -LINUX_EOPNOTSUPP;
    }
    if (length != size) return -LINUX_EINVAL;
    __builtin_memcpy(scalar, value, size);
    return 0;
}

/** @brief Decode checked station attributes, including idempotent owner flags.
 * @param h Checked netlink framing. @param request Zero-initialized destination.
 * @return Zero or a negative Linux errno.
 */
static int wlan_parse(const struct nlmsghdr *h, struct wlan_nl_request *request)
{
    uint32_t offset = NLMSG_HDRLEN + GENL_HDRLEN;
    uint64_t seen[5] = {0};
    while (offset < h->nlmsg_len) {
        uint32_t remaining = h->nlmsg_len - offset;
        if (remaining < NLA_HDRLEN) return -LINUX_EINVAL;
        const struct nlattr *attr = (const void *)((const uint8_t *)h + offset);
        uint16_t type = attr->nla_type & NLA_TYPE_MASK;
        if (attr->nla_len < NLA_HDRLEN || attr->nla_len > remaining) return -LINUX_EINVAL;
        if (type >= 320) return -LINUX_EOPNOTSUPP;
        uint64_t bit = 1ULL << (type % 64);
        if ((seen[type / 64] & bit) && type != NL80211_ATTR_SOCKET_OWNER) return -LINUX_EINVAL;
        seen[type / 64] |= bit;
        int rc = wlan_parse_attr(request, type, (const uint8_t *)attr + NLA_HDRLEN,
                                 attr->nla_len - NLA_HDRLEN);
        if (rc) return rc;
        uint32_t aligned = NLA_ALIGN(attr->nla_len);
        offset += aligned < remaining ? aligned : remaining;
    }
    return 0;
}

/** @brief Produce the Linux wireless-device identity of one station interface.
 * @param iface Borrowed station. @return Stable wiphy index and station identifier.
 */
static uint64_t wlan_device_id(const struct net_interface *iface)
{
    return ((uint64_t)iface->index << 32) | 1u;
}

/** @brief Append the station identity used by interface, BSS and station replies.
 * @param b Reply builder. @param start Message offset. @param iface Live station.
 * @return Zero or -ENOBUFS.
 */
static int wlan_identity(struct nl_builder *b, uint32_t start, const struct net_interface *iface)
{
    uint64_t wdev = wlan_device_id(iface);
    int rc = nl_attr(b, start, NL80211_ATTR_WIPHY, &iface->index, sizeof(iface->index));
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
    uint32_t iftype = NL80211_IFTYPE_STATION;
    int rc = wlan_reply(b, h->nlmsg_seq, nl80211_is_dump(h) ? NLM_F_MULTI : 0,
                        NL80211_CMD_NEW_INTERFACE);
    if (!rc) rc = wlan_identity(b, start, iface);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_IFNAME, iface->name,
                          (uint32_t)__builtin_strlen(iface->name) + 1u);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_IFTYPE, &iftype, sizeof(iftype));
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_MAC, net_interface_mac(b->net_ns, iface->index), 6);
    if (!rc && iface->wlan->association)
        rc = nl_attr(b, start, NL80211_ATTR_WIPHY_FREQ, &iface->wlan->connected.network.frequency,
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
    const uint8_t max_ssids = 1;
    const uint32_t commands[] = {
        NL80211_CMD_GET_INTERFACE, NL80211_CMD_SET_INTERFACE,
        NL80211_CMD_GET_STATION, NL80211_CMD_SET_STATION,
        NL80211_CMD_TRIGGER_SCAN,
        NL80211_CMD_GET_SCAN, NL80211_CMD_CONNECT, NL80211_CMD_DISCONNECT,
    };
    char name[16] = "phy";
    uint32_t index = iface->index;
    char digits[10];
    unsigned count = 0;
    do {
        digits[count++] = '0' + (index % 10);
        index /= 10;
    } while (index);
    for (unsigned i = 0; i < count; ++i) name[3 + i] = digits[count - 1 - i];

    uint32_t start = b->used;
    int rc = wlan_reply(b, h->nlmsg_seq, nl80211_is_dump(h) ? NLM_F_MULTI : 0,
                        NL80211_CMD_NEW_WIPHY);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_WIPHY, &iface->index, sizeof(iface->index));
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_WIPHY_NAME, name, 4 + count);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_MAX_NUM_SCAN_SSIDS, &max_ssids, sizeof(max_ssids));
    uint32_t nest = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_SUPPORTED_IFTYPES | NLA_F_NESTED, NULL, 0);
    if (!rc) rc = nl_attr(b, start, NL80211_IFTYPE_STATION, NULL, 0);
    if (!rc) nl_nest_end(b, nest);
    nest = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_SUPPORTED_COMMANDS | NLA_F_NESTED, NULL, 0);
    for (unsigned i = 0; !rc && i < sizeof(commands) / sizeof(*commands); ++i)
        rc = nl_attr(b, start, (uint16_t)(i + 1), &commands[i], sizeof(commands[i]));
    const struct net_wlan_capabilities *caps = &iface->wlan->capabilities;
    if (caps->security & NET_WLAN_SECURITY_WPA2_PSK) {
        const uint32_t key_commands[] = {NL80211_CMD_NEW_KEY, NL80211_CMD_DEL_KEY, NL80211_CMD_SET_KEY};
        for (unsigned i = 0; !rc && i < sizeof(key_commands) / sizeof(*key_commands); ++i)
            rc = nl_attr(b, start, (uint16_t)(sizeof(commands) / sizeof(*commands) + i + 1),
                &key_commands[i], sizeof(key_commands[i]));
    }
    if (caps->security & NET_WLAN_SECURITY_SAE) {
        const uint32_t auth_commands[] = {
            NL80211_CMD_REGISTER_FRAME, NL80211_CMD_FRAME, NL80211_CMD_EXTERNAL_AUTH,
        };
        for (unsigned i = 0; !rc && i < sizeof(auth_commands) / sizeof(*auth_commands); ++i)
            rc = nl_attr(b, start, (uint16_t)(sizeof(commands) / sizeof(*commands) + 4 + i),
                            &auth_commands[i], sizeof(auth_commands[i]));
    }
    if (!rc) nl_nest_end(b, nest);
    if (!rc && (caps->security & NET_WLAN_SECURITY_WPA2_PSK)) {
        const uint32_t ciphers[] = {0x000fac04, 0x000fac06};
        uint32_t size = caps->security & NET_WLAN_SECURITY_PMF ? sizeof(ciphers) : sizeof(ciphers[0]);
        rc = nl_attr(b, start, NL80211_ATTR_CIPHER_SUITES, ciphers, size);
    }
    if (!rc && (caps->security & NET_WLAN_SECURITY_PMF)) {
        const uint8_t features[] = {0, 0, 1u << 5}; /* NL80211_EXT_FEATURE_MFP_OPTIONAL = 21. */
        rc = nl_attr(b, start, NL80211_ATTR_EXT_FEATURES, features, sizeof(features));
    }
    if (!rc && (caps->security & NET_WLAN_SECURITY_WPA2_PSK)) {
        const uint32_t suites[] = {0x000fac02u, 0x000fac08u};
        uint32_t size = caps->security & NET_WLAN_SECURITY_SAE ? sizeof(suites) : sizeof(suites[0]);
        rc = nl_attr(b, start, NL80211_ATTR_AKM_SUITES, suites, size);
    }
    if (!rc && (caps->security & NET_WLAN_SECURITY_SAE)) {
        const uint32_t features = 1u << 5; /* NL80211_FEATURE_SAE. */
        rc = nl_attr(b, start, NL80211_ATTR_FEATURE_FLAGS, &features, sizeof(features));
    }
    uint32_t bands = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_WIPHY_BANDS, NULL, 0);
    for (unsigned band = 0; !rc && band < NET_WLAN_BAND_MAX; ++band) {
        bool present = false;
        for (uint32_t i = 0; i < caps->count; ++i)
            if (caps->channels[i].band == band) present = true;
        if (!present) continue;
        uint32_t band_nest = b->used;
        rc = nl_attr(b, start, (uint16_t)band, NULL, 0);
        uint32_t freqs = b->used;
        if (!rc) rc = nl_attr(b, start, NL80211_BAND_ATTR_FREQS, NULL, 0);
        for (uint32_t i = 0; !rc && i < caps->count; ++i) {
            if (caps->channels[i].band != band) continue;
            uint32_t frequency = b->used;
            rc = nl_attr(b, start, (uint16_t)i, NULL, 0);
            if (!rc) rc = nl_attr(b, start, 1, &caps->channels[i].frequency, sizeof(uint32_t));
            if (!rc) nl_nest_end(b, frequency);
        }
        if (!rc) nl_nest_end(b, freqs);
        uint32_t rates = b->used;
        if (!rc) rc = nl_attr(b, start, NL80211_BAND_ATTR_RATES, NULL, 0);
        uint16_t rate_index = 0;
        for (unsigned i = 0; !rc && i < NET_WLAN_RATE_MAX; ++i) {
            uint32_t bitrate = caps->bitrates[band][i];
            if (!bitrate) continue;
            uint32_t rate = b->used;
            rc = nl_attr(b, start, rate_index++, NULL, 0);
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
 * @param ies Complete validated information elements retained with entry.
 */
static int wlan_bss(struct nl_builder *b, const struct nlmsghdr *h,
                    const struct net_interface *iface, const struct net_wlan_bss *entry,
                    const struct net_wlan_ies *ies)
{
    const struct net_wlan_target *target = &entry->network;
    uint32_t start = b->used;
    int rc = wlan_reply(b, h->nlmsg_seq, NLM_F_MULTI, NL80211_CMD_NEW_SCAN_RESULTS);
    if (!rc) rc = wlan_identity(b, start, iface);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_GENERATION, &iface->wlan->generation, sizeof(uint32_t));
    uint32_t nest = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_BSS | NLA_F_NESTED, NULL, 0);
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_BSSID, target->bssid, sizeof(target->bssid));
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_FREQUENCY, &target->frequency, sizeof(target->frequency));
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_BEACON_INTERVAL, &entry->beacon_interval, sizeof(uint16_t));
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_CAPABILITY, &entry->capability, sizeof(uint16_t));
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_SIGNAL_MBM, &entry->signal_mbm, sizeof(entry->signal_mbm));
    if (!rc) rc = nl_attr(b, start, NL80211_BSS_INFORMATION_ELEMENTS, ies->bytes, ies->length);
    if (!rc && iface->wlan->association &&
        !__builtin_memcmp(iface->wlan->connected.network.bssid, target->bssid, 6)) {
        uint32_t status = NL80211_BSS_STATUS_ASSOCIATED;
        rc = nl_attr(b, start, NL80211_BSS_STATUS, &status, sizeof(status));
    }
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
    int32_t dbm = iface->wlan->connected.signal_mbm / 100;
    int8_t signal = dbm < INT8_MIN ? INT8_MIN : dbm > INT8_MAX ? INT8_MAX : (int8_t)dbm;
    uint32_t start = b->used;
    int rc = wlan_reply(b, h->nlmsg_seq, nl80211_is_dump(h) ? NLM_F_MULTI : 0,
                        NL80211_CMD_NEW_STATION);
    if (!rc) rc = wlan_identity(b, start, iface);
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_MAC, iface->wlan->connected.network.bssid, 6);
    uint32_t nest = b->used;
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_STA_INFO | NLA_F_NESTED, NULL, 0);
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_RX_BYTES64, &counters.rx_bytes, sizeof(uint64_t));
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_TX_BYTES64, &counters.tx_bytes, sizeof(uint64_t));
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_RX_PACKETS, &rx_packets, sizeof(rx_packets));
    if (!rc) rc = nl_attr(b, start, NL80211_STA_INFO_TX_PACKETS, &tx_packets, sizeof(tx_packets));
    const struct { uint32_t mask, set; } flags = {
        .mask = NL80211_STA_FLAG_AUTHORIZED,
        .set = iface->wlan->authorized ? NL80211_STA_FLAG_AUTHORIZED : 0,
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
           (!request->phy || request->phy == iface->index) &&
           (!request->wdev || request->wdev == wlan_device_id(iface));
}

/** @brief Answer a single-device query or dump all matching station interfaces/radios.
 * @param b Reply builder. @param h Original request. @param request Device selectors.
 * @param radio True for a wiphy query. @return Zero or negative errno.
 */
static int wlan_devices(struct nl_builder *b, const struct nlmsghdr *h,
                        const struct wlan_nl_request *request, bool radio)
{
    bool dump = nl80211_is_dump(h);
    if (!dump && !request->ifindex && !request->phy && !request->wdev) return -LINUX_EINVAL;
    for (uint32_t index = net_interface_next(b->net_ns, 0); index;
         index = net_interface_next(b->net_ns, index)) {
        struct net_interface *iface = net_interface_get(b->net_ns, index);
        if (!wlan_selected(iface, request)) continue;
        int rc = radio ? wlan_radio(b, h, iface) : wlan_interface(b, h, iface);
        if (rc || !dump) return rc;
    }
    return dump ? nl_done(b, h->nlmsg_seq) : -LINUX_ENODEV;
}

/** @copydoc nl80211_request */
int nl80211_request(struct nl_builder *b, const struct nlmsghdr *h)
{
    const struct genlmsghdr *header = (const void *)(h + 1);
    if (header->cmd == NL80211_CMD_SET_KEY || header->cmd == NL80211_CMD_NEW_KEY ||
        header->cmd == NL80211_CMD_DEL_KEY) return nl80211_key_request(b, h);
    if (header->cmd == NL80211_CMD_REGISTER_FRAME || header->cmd == NL80211_CMD_FRAME ||
        header->cmd == NL80211_CMD_EXTERNAL_AUTH) return nl80211_auth_request(b, h);
    struct wlan_nl_request request = {0};
    int rc = wlan_parse(h, &request);
    if (rc) return rc;
    bool dump = nl80211_is_dump(h);
    switch (header->cmd) {
    case NL80211_CMD_GET_WIPHY:
    case NL80211_CMD_GET_INTERFACE:
        return wlan_devices(b, h, &request, header->cmd == NL80211_CMD_GET_WIPHY);
    case NL80211_CMD_GET_PROTOCOL_FEATURES: {
        uint32_t start = b->used, features = 0;
        if (dump) return -LINUX_EINVAL;
        rc = wlan_reply(b, h->nlmsg_seq, 0, header->cmd);
        return rc ? rc : nl_attr(b, start, NL80211_ATTR_PROTOCOL_FEATURES, &features, sizeof(features));
    }
    default:
        break;
    }

    uint32_t ifindex = request.ifindex;
    if (!ifindex) ifindex = (uint32_t)(request.wdev >> 32);
    struct net_interface *iface = net_interface_get(b->net_ns, ifindex);
    if (!wlan_selected(iface, &request)) return -LINUX_ENODEV;
    if (header->cmd == NL80211_CMD_GET_SCAN) {
        if (!dump) return -LINUX_EINVAL;
        for (uint32_t i = 0; i < iface->wlan->scan_count; ++i) {
            uint32_t start = b->used;
            rc = wlan_bss(b, h, iface, &iface->wlan->scan[i], &iface->wlan->scan_ies[i]);
            if (rc == -LINUX_ENOBUFS && start) {
                b->used = start;
                rc = nl_next_datagram(b);
                if (!rc)
                    rc = wlan_bss(b, h, iface, &iface->wlan->scan[i], &iface->wlan->scan_ies[i]);
            }
            if (rc) return rc;
        }
        return nl_done(b, h->nlmsg_seq);
    }
    if (header->cmd == NL80211_CMD_GET_STATION) {
        if (iface->wlan->association &&
            (dump || !__builtin_memcmp(iface->wlan->connected.network.bssid, request.command.target.bssid, 6)))
            rc = wlan_peer(b, h, iface);
        else if (!dump)
            return -LINUX_ENOENT;
        return !rc && dump ? nl_done(b, h->nlmsg_seq) : rc;
    }
    if (dump) return -LINUX_EINVAL;
    if (!task_ns_capable(sched_current_task(), b->net_ns ? b->net_ns->user_ns : NULL, CAP_NET_ADMIN))
        return -LINUX_EPERM;
    switch (header->cmd) {
    case NL80211_CMD_SET_INTERFACE:
        return request.iftype == NL80211_IFTYPE_STATION ? 0 : -LINUX_EOPNOTSUPP;
    case NL80211_CMD_SET_STATION:
        if (!request.has_mac || !request.has_station_flags) return -LINUX_EINVAL;
        if (request.station_flags.set & ~request.station_flags.mask) return -LINUX_EINVAL;
        if (request.station_flags.mask & ~NL80211_STA_FLAG_AUTHORIZED)
            return -LINUX_EOPNOTSUPP;
        return net_wlan_authorize(iface, request.command.target.bssid,
                                  request.station_flags.mask ?
                                  (request.station_flags.set & NL80211_STA_FLAG_AUTHORIZED) != 0 :
                                  iface->wlan->authorized);
    case NL80211_CMD_TRIGGER_SCAN:
        if (request.scan_flags & ~NL80211_SCAN_FLAG_COLOCATED_6GHZ)
            return -LINUX_EOPNOTSUPP;
        /* This hint only changes discovery on 6 GHz. Legacy-band providers
         * can perform their ordinary scan. Require an implemented 6 GHz
         * policy before admitting the hint on a future provider of that band.
         */
        for (uint32_t i = 0; request.scan_flags && i < iface->wlan->capabilities.count; ++i)
            if (iface->wlan->capabilities.channels[i].band == NL80211_BAND_6GHZ)
                return -LINUX_EOPNOTSUPP;
        request.command.command = NET_WLAN_SCAN;
        break;
    case NL80211_CMD_CONNECT:
        request.command.command = NET_WLAN_CONNECT;
        break;
    case NL80211_CMD_DISCONNECT:
        request.command.command = NET_WLAN_DISCONNECT;
        if (!request.command.reason) request.command.reason = 3;
        break;
    default:
        return -LINUX_EOPNOTSUPP;
    }
    rc = net_wlan_submit(iface, &request.command);
    if (!rc && request.command.command == NET_WLAN_CONNECT) {
        iface->wlan->owner_port = request.socket_owner || request.command.security.akm_suite == 0x000fac08u ?
                                  b->port : 0;
        iface->wlan->controlled_port = request.control_port || request.command.security.wpa_versions;
    }
    return rc;
}

/** @copydoc nl80211_event */
int nl80211_event(struct nl_builder *b, const struct net_interface *iface,
                  const struct net_wlan_event *event, bool local, uint32_t *out_group)
{
    uint8_t command;
    *out_group = NL80211_MLME_GROUP;
    switch (event->type) {
    case NET_WLAN_SCAN_DONE:
        command = event->status ? NL80211_CMD_SCAN_ABORTED : NL80211_CMD_NEW_SCAN_RESULTS;
        *out_group = NL80211_SCAN_GROUP;
        break;
    case NET_WLAN_CONNECT_RESULT:
        command = NL80211_CMD_CONNECT;
        break;
    case NET_WLAN_LINK_LOST:
        command = NL80211_CMD_DISCONNECT;
        break;
    case NET_WLAN_EXTERNAL_AUTH_START:
        command = NL80211_CMD_EXTERNAL_AUTH;
        break;
    case NET_WLAN_MGMT_RECEIVED:
        command = NL80211_CMD_FRAME;
        break;
    default:
        return -LINUX_EINVAL;
    }
    uint32_t start = b->used;
    int rc = wlan_reply(b, 0, 0, command);
    if (!rc) rc = wlan_identity(b, start, iface);
    if (rc || event->type == NET_WLAN_SCAN_DONE) return rc;
    if (event->type == NET_WLAN_EXTERNAL_AUTH_START) {
        const uint32_t action = 0, suite = iface->wlan->pending.security.akm_suite;
        rc = nl_attr(b, start, NL80211_ATTR_EXTERNAL_AUTH_ACTION, &action, sizeof(action));
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_AKM_SUITES, &suite, sizeof(suite));
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_BSSID, event->bss.network.bssid, 6);
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_SSID, event->bss.network.ssid,
                                event->bss.network.ssid_len);
        return rc;
    }
    if (event->type == NET_WLAN_MGMT_RECEIVED) {
        rc = nl_attr(b, start, NL80211_ATTR_WIPHY_FREQ, &event->bss.network.frequency, sizeof(uint32_t));
        const struct net_wlan_ies *ies = &iface->wlan->incoming_ies;
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_FRAME, ies->bytes, ies->length);
        return rc;
    }
    rc = nl_attr(b, start, NL80211_ATTR_MAC, event->bss.network.bssid, 6);
    if (event->type == NET_WLAN_CONNECT_RESULT) {
        if (!rc) rc = nl_attr(b, start, NL80211_ATTR_STATUS_CODE, &event->status, sizeof(event->status));
        const struct net_wlan_ies *ies = &iface->wlan->incoming_ies;
        if (!rc && ies->length)
            rc = nl_attr(b, start, NL80211_ATTR_RESP_IE, ies->bytes, ies->length);
        if (!rc && ies->request_length)
            rc = nl_attr(b, start, NL80211_ATTR_REQ_IE, ies->bytes + ies->length, ies->request_length);
        if (!rc && event->timed_out) {
            uint32_t reason = 0; /* NL80211_TIMEOUT_UNSPECIFIED */
            rc = nl_attr(b, start, NL80211_ATTR_TIMED_OUT, NULL, 0);
            if (!rc) rc = nl_attr(b, start, NL80211_ATTR_TIMEOUT_REASON, &reason, sizeof(reason));
        }
        return rc;
    }
    if (!rc) rc = nl_attr(b, start, NL80211_ATTR_REASON_CODE, &event->reason, sizeof(event->reason));
    if (!rc && !local) rc = nl_attr(b, start, NL80211_ATTR_DISCONNECTED_BY_AP, NULL, 0);
    return rc;
}
