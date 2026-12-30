/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_interface.h>
#include <net/net_namespace.h>
#include "core.h"
#include <reliefnt/sched.h>
#include <linux/user_namespace.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include "../socket/netlink_internal.h"

/** @brief One parsed Linux key request, erased before returning to the caller. */
struct wlan_key_parse {
    struct cfg80211_key key;
    uint64_t wdev;
    uint32_t ifindex, phy, seen, type;
    bool has_mac, nested, has_phy;
};

/** @brief Parse the unicast/multicast flags for a default key.
 * @param data Borrowed nested attributes. @param length Extent.
 * @param out Writable flag mask. @return Zero or negative errno.
 */
static int key_default_types(const uint8_t *data, uint32_t length, uint8_t *out)
{
    *out = 0;
    for (uint32_t offset = 0; offset < length;) {
        if (length - offset < NLA_HDRLEN) return -EINVAL;
        const struct nlattr *attr = (const void *)(data + offset);
        uint16_t type = attr->nla_type & NLA_TYPE_MASK;
        if (attr->nla_len != NLA_HDRLEN || type < NL80211_KEY_DEFAULT_TYPE_UNICAST || type > NL80211_KEY_DEFAULT_TYPE_MULTICAST ||
            (*out & (1u << (type - 1)))) return -EINVAL;
        *out |= 1u << (type - 1);
        offset += NLA_ALIGN(attr->nla_len);
    }
    return *out ? 0 : -EINVAL;
}

/** @brief Copy one nested or legacy-flat key field with duplicate validation.
 * @param parsed Zeroed parsed request. @param type Normalized key field ID.
 * @param data Borrowed field. @param length Bytes.
 * @return Zero or negative errno, preserving bounded key and sequence arrays.
 */
static int key_field(struct wlan_key_parse *parsed, uint16_t type,
                       const void *data, uint32_t length)
{
    if (!type || type > NL80211_KEY_MODE) return -EOPNOTSUPP;
    if (parsed->seen & (1u << type)) return -EINVAL;
    parsed->seen |= 1u << type;
    struct cfg80211_key *key = &parsed->key;
    void *destination;
    uint32_t size;
    switch (type) {
    case NL80211_KEY_DATA:
        if (!length || length > sizeof(key->key)) return -EINVAL;
        key->key_length = (uint8_t)length;
        destination = key->key; size = length; break;
    case NL80211_KEY_SEQ:
        if (length != sizeof(key->sequence)) return -EINVAL;
        key->sequence_length = (uint8_t)length;
        destination = key->sequence; size = length; break;
    case NL80211_KEY_IDX:
        destination = &key->index; size = sizeof(key->index); break;
    case NL80211_KEY_CIPHER:
        destination = &key->cipher; size = sizeof(key->cipher); break;
    case NL80211_KEY_TYPE:
        destination = &parsed->type; size = sizeof(parsed->type); break;
    case NL80211_KEY_MODE:
        destination = &key->mode; size = sizeof(key->mode); break;
    case NL80211_KEY_DEFAULT:
    case NL80211_KEY_DEFAULT_MGMT:
        return length ? -EINVAL : 0;
    case NL80211_KEY_DEFAULT_TYPES:
        return key_default_types(data, length, &key->default_types);
    default:
        return -EOPNOTSUPP;
    }
    if (length != size) return -EINVAL;
    memcpy(destination, data, size);
    return 0;
}

/** @brief Import the modern NL80211_ATTR_KEY nested representation.
 * @param parsed Owned parse state. @param data Borrowed attribute region.
 * @param length Bytes. @return Zero or a framing/field errno.
 */
static int key_nested(struct wlan_key_parse *parsed, const uint8_t *data, uint32_t length)
{
    if (parsed->seen || parsed->nested) return -EINVAL;
    parsed->nested = true;
    for (uint32_t offset = 0; offset < length;) {
        if (length - offset < NLA_HDRLEN) return -EINVAL;
        const struct nlattr *attr = (const void *)(data + offset);
        if (attr->nla_len < NLA_HDRLEN || attr->nla_len > length - offset)
            return -EINVAL;
        int rc = key_field(parsed, attr->nla_type & NLA_TYPE_MASK, attr + 1,
                             attr->nla_len - NLA_HDRLEN);
        if (rc) return rc;
        uint32_t aligned = NLA_ALIGN(attr->nla_len);
        offset += aligned < length - offset ? aligned : length - offset;
    }
    return 0;
}

/** @brief Parse selectors and either supported key-attribute encoding.
 * @param h Checked netlink/generic framing. @param parsed Zeroed destination.
 * @return Zero or negative errno for malformed, ambiguous or unsupported fields.
 */
static int key_parse(const struct nlmsghdr *h, struct wlan_key_parse *parsed)
{
    uint64_t seen[NL80211_ATTR_MAX / 64 + 1] = {0};
    for (uint32_t offset = NLMSG_HDRLEN + GENL_HDRLEN; offset < h->nlmsg_len;) {
        uint32_t remaining = h->nlmsg_len - offset;
        if (remaining < NLA_HDRLEN) return -EINVAL;
        const struct nlattr *attr = (const void *)((const uint8_t *)h + offset);
        uint16_t type = attr->nla_type & NLA_TYPE_MASK;
        if (attr->nla_len < NLA_HDRLEN || attr->nla_len > remaining) return -EINVAL;
        if (type > NL80211_ATTR_MAX) return -EOPNOTSUPP;
        uint64_t bit = 1ULL << (type % 64);
        if (seen[type / 64] & bit) return -EINVAL;
        seen[type / 64] |= bit;
        uint32_t length = attr->nla_len - NLA_HDRLEN, size = 0;
        const void *data = attr + 1;
        void *destination = NULL;
        int rc = 0;
        uint16_t field = 0;
        switch (type) {
        case NL80211_ATTR_WIPHY:
            parsed->has_phy = true;
            destination = &parsed->phy; size = sizeof(parsed->phy); break;
        case NL80211_ATTR_IFINDEX:
            destination = &parsed->ifindex; size = sizeof(parsed->ifindex); break;
        case NL80211_ATTR_MAC:
            parsed->has_mac = true;
            destination = parsed->key.peer; size = sizeof(parsed->key.peer); break;
        case NL80211_ATTR_KEY_DATA: field = NL80211_KEY_DATA; break;
        case NL80211_ATTR_KEY_IDX: field = NL80211_KEY_IDX; break;
        case NL80211_ATTR_KEY_CIPHER: field = NL80211_KEY_CIPHER; break;
        case NL80211_ATTR_KEY_SEQ: field = NL80211_KEY_SEQ; break;
        case NL80211_ATTR_KEY_DEFAULT: field = NL80211_KEY_DEFAULT; break;
        case NL80211_ATTR_KEY_DEFAULT_MGMT: field = NL80211_KEY_DEFAULT_MGMT; break;
        case NL80211_ATTR_KEY_TYPE: field = NL80211_KEY_TYPE; break;
        case NL80211_ATTR_KEY: rc = key_nested(parsed, data, length); break;
        case NL80211_ATTR_KEY_DEFAULT_TYPES: field = NL80211_KEY_DEFAULT_TYPES; break;
        case NL80211_ATTR_WDEV:
            destination = &parsed->wdev; size = sizeof(parsed->wdev); break;
        default: return -EOPNOTSUPP;
        }
        if (field) {
            if (parsed->nested) return -EINVAL;
            rc = key_field(parsed, field, data, length);
        }
        if (rc) return rc;
        if (destination) {
            if (length != size) return -EINVAL;
            memcpy(destination, data, size);
        }
        uint32_t aligned = NLA_ALIGN(attr->nla_len);
        offset += aligned < remaining ? aligned : remaining;
    }
    return 0;
}

/** @brief Validate the supported station key policy and admit its reserved ACK.
 * @param b Socket-backed builder. @param h Checked request. @param parsed Parsed fields.
 * @return Deferred admission or negative errno. Validates before provider mutation.
 */
static int key_admit(struct nl_builder *b, const struct nlmsghdr *h, struct wlan_key_parse *parsed)
{
    const struct genlmsghdr *body = (const void *)(h + 1);
    if ((h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP) return -EINVAL;
    struct net_interface *iface = nl80211_get_interface(b->net_ns, parsed->ifindex, parsed->wdev,
                                                       parsed->has_phy, parsed->phy);
    if (!iface) return -ENODEV;
    if (!task_ns_capable(sched_current_task(), b->net_ns ? b->net_ns->user_ns : NULL, CAP_NET_ADMIN))
        return -EPERM;
    struct cfg80211_key *key = &parsed->key;
    if (!(parsed->seen & (1u << NL80211_KEY_IDX))) return -EINVAL;
    bool has_type = parsed->seen & (1u << NL80211_KEY_TYPE);
    if (parsed->type > NL80211_KEYTYPE_PAIRWISE || key->mode > NL80211_KEY_SET_TX) return -EOPNOTSUPP;
    static const uint8_t empty[6], broadcast[6] = {255,255,255,255,255,255};
    if (parsed->has_mac) {
        if (!memcmp(key->peer, empty, 6)) return -EINVAL;
        if ((key->peer[0] & 1u) && memcmp(key->peer, broadcast, 6)) return -EINVAL;
        key->pairwise = !(key->peer[0] & 1u);
    }
    if (has_type && parsed->type != key->pairwise) return -EINVAL;
    if (key->index > 5 || (key->pairwise && key->index)) return -EOPNOTSUPP;
    bool data = parsed->seen & (1u << NL80211_KEY_DATA);
    bool cipher = parsed->seen & (1u << NL80211_KEY_CIPHER);
    bool sequence = parsed->seen & (1u << NL80211_KEY_SEQ);
    bool default_key = parsed->seen & (1u << NL80211_KEY_DEFAULT);
    bool default_mgmt = parsed->seen & (1u << NL80211_KEY_DEFAULT_MGMT);
    key->command = body->cmd;
    if (body->cmd == NL80211_CMD_NEW_KEY) {
        if (!data || !cipher || key->key_length != 16 || default_key || default_mgmt)
            return -EINVAL;
        if (key->cipher != WLAN_CIPHER_SUITE_CCMP && key->cipher != WLAN_CIPHER_SUITE_AES_CMAC)
            return -EOPNOTSUPP;
        if ((key->cipher == WLAN_CIPHER_SUITE_AES_CMAC) != (key->index >= 4) ||
            (key->cipher == WLAN_CIPHER_SUITE_AES_CMAC && key->pairwise) || key->default_types)
            return -EINVAL;
        bool supported = false;
        struct wiphy *wiphy = iface->wlan->wiphy;
        for (int i = 0; i < wiphy->n_cipher_suites; ++i)
            if (wiphy->cipher_suites[i] == key->cipher) supported = true;
        if (!supported) return -EOPNOTSUPP;
    } else {
        if (data || cipher || sequence) return -EINVAL;
        if (body->cmd == NL80211_CMD_DEL_KEY) {
            if (default_key || default_mgmt || key->mode || key->default_types) return -EINVAL;
            if (!iface->wlan->connected) return -ENOENT;
        } else {
            if (default_key == default_mgmt || key->pairwise || key->mode) return -EOPNOTSUPP;
            if (default_mgmt != (key->index >= 4)) return -EINVAL;
            key->default_mgmt = default_mgmt;
            if (!default_mgmt && !key->default_types) key->default_types = BIT(0) | BIT(1);
        }
    }
    if (!iface->wlan->connected) return -ENOTCONN;
    if (key->pairwise && memcmp(key->peer, cfg80211_current_bss(iface->wlan)->bssid, ETH_ALEN))
        return -ENOENT;
    return nl_wlan_key_submit(b, h, iface, key);
}

/** @copydoc nl80211_key_request */
int nl80211_key_request(struct nl_builder *b, const struct nlmsghdr *h)
{
    struct wlan_key_parse parsed = {0};
    int rc = key_parse(h, &parsed);
    if (!rc) rc = key_admit(b, h, &parsed);
    memzero_explicit(&parsed, sizeof(parsed));
    return rc;
}

static int apply_key(struct wireless_dev *wdev, const struct cfg80211_key *key)
{
    struct wiphy *wiphy = wdev->wiphy;
    const struct cfg80211_ops *ops = wiphy_to_rdev(wiphy)->ops;
    struct net_device *dev = wdev->netdev;
    const u8 *peer = key->pairwise ? key->peer : NULL;
    switch (key->command) {
    case NL80211_CMD_NEW_KEY: {
        struct key_params params = {
            .key = key->key, .key_len = key->key_length,
            .seq = key->sequence_length ? key->sequence : NULL, .seq_len = key->sequence_length,
            .cipher = key->cipher, .mode = key->mode,
        };
        return ops->add_key(wiphy, dev, -1, key->index, key->pairwise, peer, &params);
    }
    case NL80211_CMD_DEL_KEY:
        return ops->del_key(wiphy, dev, -1, key->index, key->pairwise, peer);
    case NL80211_CMD_SET_KEY:
        if (key->default_mgmt) return ops->set_default_mgmt_key(wiphy, dev, -1, key->index);
        return ops->set_default_key(wiphy, dev, -1, key->index, key->default_types & BIT(0),
                                    key->default_types & BIT(1));
    default:
        return -EOPNOTSUPP;
    }
}

void cfg80211_key_cancel(struct wireless_dev *wdev, int err)
{
    struct cfg80211_key *key = &wdev->conn->key;
    u64 token = key->token;
    if (!token) return;
    cancel_delayed_work(&wdev->conn->key_work);
    memzero_explicit(key, sizeof(*key));
    netlink_wlan_key_complete(NULL, wdev->netdev->ifindex, token, err);
}

/* Driver calls are synchronous and may sleep. Drop all references to the
 * requesting socket before calling them, then resolve the reserved reply by
 * token. A teardown concurrent with a firmware wait can retire that token. */
void cfg80211_key_work(struct work_struct *work)
{
    struct cfg80211_conn *conn = container_of(to_delayed_work(work), struct cfg80211_conn, key_work);
    struct wireless_dev *wdev = conn->wdev;
    if (!conn->key.token) return;
    struct net_device *dev = dev_get_by_index(&init_net, wdev->netdev->ifindex);
    if (!dev) {
        cfg80211_key_cancel(wdev, -ENODEV);
        return;
    }
    if (!mutex_trylock(&wdev->wiphy->mtx)) {
        if (time_after_eq(jiffies, conn->key_deadline))
            cfg80211_key_cancel(wdev, -ETIMEDOUT);
        else schedule_delayed_work(&conn->key_work, 1);
        dev_put(dev);
        return;
    }
    struct cfg80211_key key = conn->key;
    int rc = !wdev->connected || conn->disconnecting ? -ENOTCONN : apply_key(wdev, &key);
    if (conn->key.token == key.token) cfg80211_key_cancel(wdev, rc);
    memzero_explicit(&key, sizeof(key));
    wiphy_unlock(wdev->wiphy);
    dev_put(dev);
}

int cfg80211_key_submit(struct wireless_dev *wdev, struct cfg80211_key *key)
{
    static u64 last_token;
    struct cfg80211_conn *conn = wdev->conn;
    const struct cfg80211_ops *ops = wiphy_to_rdev(wdev->wiphy)->ops;
    if (!netif_running(wdev->netdev)) return -ENETDOWN;
    if (!wdev->connected) return -ENOTCONN;
    if (conn->key.token || conn->disconnecting || conn->leave_pending) return -EBUSY;
    if ((key->command == NL80211_CMD_NEW_KEY && !ops->add_key) ||
        (key->command == NL80211_CMD_DEL_KEY && !ops->del_key) ||
        (key->command == NL80211_CMD_SET_KEY &&
            (key->default_mgmt ? !ops->set_default_mgmt_key : !ops->set_default_key)))
        return -EOPNOTSUPP;
    if (!++last_token) ++last_token;
    key->token = last_token;
    conn->key = *key;
    conn->key_deadline = jiffies + 5 * HZ;
    if (schedule_delayed_work(&conn->key_work, 0)) return 0;
    memzero_explicit(&conn->key, sizeof(conn->key));
    return -EBUSY;
}
