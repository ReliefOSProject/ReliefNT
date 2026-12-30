/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_interface.h>
#include <net/net_namespace.h>
#include "core.h"
#include <reliefnt/sched.h>
#include <linux/user_namespace.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include "../socket/netlink_internal.h"

/** @brief Borrowed, checked attributes of one management/external-auth command. */
struct wlan_auth_parse {
    struct cfg80211_mgmt_tx_params tx;
    struct cfg80211_external_auth_params auth;
    u32 frequency;
    uint64_t wdev, seen[NL80211_ATTR_MAX / 64 + 1];
    uint32_t ifindex, phy;
    uint16_t frame_type, match_length;
    const uint8_t *bssid, *ssid, *match;
    uint8_t ssid_length;
};

/** @brief Test presence independently of a scalar's valid zero value.
 * @param parsed Checked attribute map. @param type Linux attribute ID within NL80211_ATTR_MAX.
 * @return True when that attribute was supplied.
 */
static bool auth_has(const struct wlan_auth_parse *parsed, unsigned type)
{
    return (parsed->seen[type / 64] & (UINT64_C(1) << (type % 64))) != 0;
}

/** @brief Import one bounded selector, frame or public authentication result.
 * @param parsed Owned parse state. @param type Linux attribute ID.
 * @param data Borrowed bytes. @param length Readable extent.
 * @return Zero or a negative framing/unsupported-field errno.
 */
static int auth_attribute(struct wlan_auth_parse *parsed, unsigned type,
                            const void *data, uint32_t length)
{
    void *destination;
    uint32_t size;
    switch (type) {
    case NL80211_ATTR_WIPHY: destination = &parsed->phy; size = sizeof(parsed->phy); break;
    case NL80211_ATTR_IFINDEX: destination = &parsed->ifindex; size = sizeof(parsed->ifindex); break;
    case NL80211_ATTR_WIPHY_FREQ: destination = &parsed->frequency; size = sizeof(uint32_t); break;
    case NL80211_ATTR_FRAME:
        if (length < 30 || length > IEEE80211_MAX_DATA_LEN) return -EINVAL;
        parsed->tx.buf = data;
        parsed->tx.len = length;
        return 0;
    case NL80211_ATTR_SSID:
        if (!length || length > IEEE80211_MAX_SSID_LEN) return -EINVAL;
        parsed->ssid = data;
        parsed->ssid_length = (uint8_t)length;
        return 0;
    case NL80211_ATTR_STATUS_CODE: destination = &parsed->auth.status; size = sizeof(uint16_t); break;
    case NL80211_ATTR_PMKID:
        if (length != WLAN_PMKID_LEN) return -EINVAL;
        parsed->auth.pmkid = data;
        return 0;
    case NL80211_ATTR_FRAME_MATCH:
        if (length > IEEE80211_MAX_DATA_LEN - 24) return -EINVAL;
        parsed->match = data;
        parsed->match_length = (uint16_t)length;
        return 0;
    case NL80211_ATTR_FRAME_TYPE: destination = &parsed->frame_type; size = sizeof(uint16_t); break;
    case NL80211_ATTR_TX_NO_CCK_RATE:
        parsed->tx.no_cck = true;
        return length ? -EINVAL : 0;
    case NL80211_ATTR_DONT_WAIT_FOR_ACK:
        parsed->tx.dont_wait_for_ack = true;
        return length ? -EINVAL : 0;
    case NL80211_ATTR_WDEV: destination = &parsed->wdev; size = sizeof(parsed->wdev); break;
    case NL80211_ATTR_BSSID:
        if (length != 6) return -EINVAL;
        parsed->bssid = data;
        return 0;
    default: return -EOPNOTSUPP;
    }
    if (length != size) return -EINVAL;
    memcpy(destination, data, size);
    return 0;
}

/** @brief Parse aligned attributes with duplicate and command-specific validation.
 * @param h Checked netlink/generic framing. @param parsed Zeroed destination.
 * @return Zero or a negative errno. No provider operation runs here.
 */
static int auth_parse(const struct nlmsghdr *h, struct wlan_auth_parse *parsed)
{
    const struct genlmsghdr *body = (const void *)(h + 1);
    for (uint32_t offset = NLMSG_HDRLEN + GENL_HDRLEN; offset < h->nlmsg_len;) {
        uint32_t remaining = h->nlmsg_len - offset;
        if (remaining < NLA_HDRLEN) return -EINVAL;
        const struct nlattr *attr = (const void *)((const uint8_t *)h + offset);
        unsigned type = attr->nla_type & NLA_TYPE_MASK;
        if (attr->nla_len < NLA_HDRLEN || attr->nla_len > remaining) return -EINVAL;
        if (type > NL80211_ATTR_MAX) return -EOPNOTSUPP;
        if (auth_has(parsed, type)) return -EINVAL;
        bool selector = type == NL80211_ATTR_WIPHY || type == NL80211_ATTR_IFINDEX || type == NL80211_ATTR_WDEV;
        bool allowed = selector ||
            (body->cmd == NL80211_CMD_REGISTER_FRAME && (type == NL80211_ATTR_FRAME_MATCH || type == NL80211_ATTR_FRAME_TYPE)) ||
            (body->cmd == NL80211_CMD_FRAME && (type == NL80211_ATTR_WIPHY_FREQ || type == NL80211_ATTR_FRAME || type == NL80211_ATTR_TX_NO_CCK_RATE || type == NL80211_ATTR_DONT_WAIT_FOR_ACK)) ||
            (body->cmd == NL80211_CMD_EXTERNAL_AUTH && (type == NL80211_ATTR_SSID || type == NL80211_ATTR_STATUS_CODE || type == NL80211_ATTR_PMKID || type == NL80211_ATTR_BSSID));
        if (!allowed) return -EOPNOTSUPP;
        parsed->seen[type / 64] |= UINT64_C(1) << (type % 64);
        int rc = auth_attribute(parsed, type, attr + 1, attr->nla_len - NLA_HDRLEN);
        if (rc) return rc;
        uint32_t aligned = NLA_ALIGN(attr->nla_len);
        offset += aligned < remaining ? aligned : remaining;
    }
    return 0;
}

/** @copydoc nl80211_auth_request */
int nl80211_auth_request(struct nl_builder *b, const struct nlmsghdr *h)
{
    if ((h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP) return -EINVAL;
    struct wlan_auth_parse parsed = {0};
    int rc = auth_parse(h, &parsed);
    if (rc) return rc;
    struct net_interface *iface = nl80211_get_interface(b->net_ns, parsed.ifindex, parsed.wdev,
                                        auth_has(&parsed, NL80211_ATTR_WIPHY), parsed.phy);
    if (!iface) return -ENODEV;
    if (!task_ns_capable(sched_current_task(), b->net_ns ? b->net_ns->user_ns : NULL,
                         CAP_NET_ADMIN)) return -EPERM;
    struct wireless_dev *wdev = iface->wlan;
    struct wiphy *wiphy = wdev->wiphy;
    const struct cfg80211_ops *ops = wiphy_to_rdev(wiphy)->ops;
    const struct genlmsghdr *body = (const void *)(h + 1);
    if (body->cmd == NL80211_CMD_REGISTER_FRAME) {
        if (!auth_has(&parsed, NL80211_ATTR_FRAME_MATCH)) return -EINVAL;
        if (!auth_has(&parsed, NL80211_ATTR_FRAME_TYPE)) parsed.frame_type = IEEE80211_STYPE_ACTION;
        if (parsed.frame_type != IEEE80211_STYPE_AUTH && parsed.frame_type != IEEE80211_STYPE_ACTION)
            return -EOPNOTSUPP;
        if (parsed.frame_type == IEEE80211_STYPE_AUTH && !ops->external_auth) return -EOPNOTSUPP;
        return nl_wlan_register_frame(b, iface->index, parsed.frame_type, parsed.match, parsed.match_length);
    }
    if (!ops->external_auth) return -EOPNOTSUPP;
    struct cfg80211_conn *conn = wdev->conn;
    if (!conn->external_auth) return -ENOTCONN;
    if (body->cmd == NL80211_CMD_EXTERNAL_AUTH) {
        if (!auth_has(&parsed, NL80211_ATTR_STATUS_CODE) || !parsed.bssid) return -EINVAL;
        if (memcmp(parsed.bssid, conn->auth.bssid, ETH_ALEN) ||
            (parsed.ssid && (parsed.ssid_length != conn->ssid.ssid_len ||
             memcmp(parsed.ssid, conn->ssid.ssid, parsed.ssid_length)))) return -ENOENT;
        if (parsed.auth.status && parsed.auth.pmkid) return -EINVAL;
        memcpy(parsed.auth.bssid, parsed.bssid, ETH_ALEN);
        parsed.auth.ssid = conn->ssid;
        parsed.auth.key_mgmt_suite = conn->auth.key_mgmt_suite;
    } else {
        if (!parsed.tx.buf || parsed.frequency > UINT32_MAX / 1000) return -EINVAL;
        if (!ops->mgmt_tx) return -EOPNOTSUPP;
        if (parsed.frequency) {
            parsed.tx.chan = ieee80211_get_channel(wiphy, parsed.frequency);
            if (!parsed.tx.chan) return -EINVAL;
        }
        parsed.tx.link_id = -1;
    }
    struct net_device *dev = dev_get_by_index(b->net_ns, iface->index);
    if (!dev) return -ENODEV;
    if (!mutex_trylock(&wiphy->mtx)) rc = -EBUSY;
    else {
        if (body->cmd == NL80211_CMD_EXTERNAL_AUTH) {
            rc = ops->external_auth(wiphy, dev, &parsed.auth);
            if (!rc) conn->external_auth = false;
        } else {
            u64 cookie = 0;
            rc = ops->mgmt_tx(wiphy, wdev, &parsed.tx, &cookie);
            if (!rc && !parsed.tx.dont_wait_for_ack) {
                u32 start = b->used;
                struct genlmsghdr *reply = nl_begin(b, NL80211_FAMILY, 0, h->nlmsg_seq, sizeof(*reply));
                if (!reply) rc = -ENOBUFS;
                else {
                    *reply = (struct genlmsghdr){.cmd = NL80211_CMD_FRAME, .version = 1};
                    rc = nl_attr(b, start, NL80211_ATTR_COOKIE, &cookie, sizeof(cookie));
                }
            }
        }
        wiphy_unlock(wiphy);
    }
    dev_put(dev);
    return rc;
}
