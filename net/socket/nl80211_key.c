/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_wlan.h>
#include <reliefnt/sched.h>
#include <reliefnt/user_namespace.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include "netlink_internal.h"

enum wlan_key_attribute {
    WLAN_KEY_DATA = 1, WLAN_KEY_INDEX = 2, WLAN_KEY_CIPHER = 3,
    WLAN_KEY_SEQUENCE = 4, WLAN_KEY_DEFAULT = 5, WLAN_KEY_DEFAULT_MGMT = 6,
    WLAN_KEY_TYPE = 7, WLAN_KEY_DEFAULT_TYPES = 8, WLAN_KEY_MODE = 9,
};

/** @brief One parsed Linux key request, erased before returning to the caller. */
struct wlan_key_parse {
    struct net_wlan_key_request key;
    uint64_t wdev;
    uint32_t ifindex, phy, seen, type;
    bool has_mac, nested;
};

/** @brief Parse the unicast/multicast flags for a default key.
 * @param data Borrowed nested attributes. @param length Extent.
 * @param out Writable flag mask. @return Zero or negative errno.
 */
static int key_default_types(const uint8_t *data, uint32_t length, uint8_t *out)
{
    *out = 0;
    for (uint32_t offset = 0; offset < length;) {
        if (length - offset < NLA_HDRLEN) return -LINUX_EINVAL;
        const struct nlattr *attr = (const void *)(data + offset);
        uint16_t type = attr->nla_type & NLA_TYPE_MASK;
        if (attr->nla_len != NLA_HDRLEN || type < 1 || type > 2 ||
            (*out & (1u << (type - 1)))) return -LINUX_EINVAL;
        *out |= 1u << (type - 1);
        offset += NLA_ALIGN(attr->nla_len);
    }
    return *out ? 0 : -LINUX_EINVAL;
}

/** @brief Copy one nested or legacy-flat key field with duplicate validation.
 * @param parsed Zeroed parsed request. @param type Normalized key field ID.
 * @param data Borrowed field. @param length Bytes.
 * @return Zero or negative errno, preserving bounded key and sequence arrays.
 */
static int key_field(struct wlan_key_parse *parsed, uint16_t type,
                       const void *data, uint32_t length)
{
    if (!type || type > WLAN_KEY_MODE) return -LINUX_EOPNOTSUPP;
    if (parsed->seen & (1u << type)) return -LINUX_EINVAL;
    parsed->seen |= 1u << type;
    struct net_wlan_key_request *key = &parsed->key;
    void *destination;
    uint32_t size;
    switch (type) {
    case WLAN_KEY_DATA:
        if (!length || length > sizeof(key->key)) return -LINUX_EINVAL;
        key->key_length = (uint8_t)length;
        destination = key->key; size = length; break;
    case WLAN_KEY_SEQUENCE:
        if (length != sizeof(key->sequence)) return -LINUX_EINVAL;
        key->sequence_length = (uint8_t)length;
        destination = key->sequence; size = length; break;
    case WLAN_KEY_INDEX:
        destination = &key->index; size = sizeof(key->index); break;
    case WLAN_KEY_CIPHER:
        destination = &key->cipher; size = sizeof(key->cipher); break;
    case WLAN_KEY_TYPE:
        destination = &parsed->type; size = sizeof(parsed->type); break;
    case WLAN_KEY_MODE:
        destination = &key->mode; size = sizeof(key->mode); break;
    case WLAN_KEY_DEFAULT:
    case WLAN_KEY_DEFAULT_MGMT:
        return length ? -LINUX_EINVAL : 0;
    case WLAN_KEY_DEFAULT_TYPES:
        return key_default_types(data, length, &key->default_types);
    default:
        return -LINUX_EOPNOTSUPP;
    }
    if (length != size) return -LINUX_EINVAL;
    __builtin_memcpy(destination, data, size);
    return 0;
}

/** @brief Import the modern NL80211_ATTR_KEY nested representation.
 * @param parsed Owned parse state. @param data Borrowed attribute region.
 * @param length Bytes. @return Zero or a framing/field errno.
 */
static int key_nested(struct wlan_key_parse *parsed, const uint8_t *data, uint32_t length)
{
    if (parsed->seen || parsed->nested) return -LINUX_EINVAL;
    parsed->nested = true;
    for (uint32_t offset = 0; offset < length;) {
        if (length - offset < NLA_HDRLEN) return -LINUX_EINVAL;
        const struct nlattr *attr = (const void *)(data + offset);
        if (attr->nla_len < NLA_HDRLEN || attr->nla_len > length - offset)
            return -LINUX_EINVAL;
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
    uint64_t seen[3] = {0};
    for (uint32_t offset = NLMSG_HDRLEN + GENL_HDRLEN; offset < h->nlmsg_len;) {
        uint32_t remaining = h->nlmsg_len - offset;
        if (remaining < NLA_HDRLEN) return -LINUX_EINVAL;
        const struct nlattr *attr = (const void *)((const uint8_t *)h + offset);
        uint16_t type = attr->nla_type & NLA_TYPE_MASK;
        if (attr->nla_len < NLA_HDRLEN || attr->nla_len > remaining) return -LINUX_EINVAL;
        if (type >= 192) return -LINUX_EOPNOTSUPP;
        uint64_t bit = 1ULL << (type % 64);
        if (seen[type / 64] & bit) return -LINUX_EINVAL;
        seen[type / 64] |= bit;
        uint32_t length = attr->nla_len - NLA_HDRLEN, size = 0;
        const void *data = attr + 1;
        void *destination = NULL;
        int rc = 0;
        uint16_t field = 0;
        switch (type) {
        case 1: destination = &parsed->phy; size = sizeof(parsed->phy); break;
        case 3: destination = &parsed->ifindex; size = sizeof(parsed->ifindex); break;
        case 6:
            parsed->has_mac = true;
            destination = parsed->key.peer; size = sizeof(parsed->key.peer); break;
        case 7: case 8: case 9: case 10: case 11: field = type - 6; break;
        case 40: field = WLAN_KEY_DEFAULT_MGMT; break;
        case 55: field = WLAN_KEY_TYPE; break;
        case 80: rc = key_nested(parsed, data, length); break;
        case 110: field = WLAN_KEY_DEFAULT_TYPES; break;
        case 153: destination = &parsed->wdev; size = sizeof(parsed->wdev); break;
        default: return -LINUX_EOPNOTSUPP;
        }
        if (field) {
            if (parsed->nested) return -LINUX_EINVAL;
            rc = key_field(parsed, field, data, length);
        }
        if (rc) return rc;
        if (destination) {
            if (length != size) return -LINUX_EINVAL;
            __builtin_memcpy(destination, data, size);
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
    if ((h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP) return -LINUX_EINVAL;
    uint32_t index = parsed->ifindex ? parsed->ifindex : (uint32_t)(parsed->wdev >> 32);
    struct net_interface *iface = net_interface_get(b->net_ns, index);
    if (!iface || !iface->wlan || (parsed->phy && parsed->phy != index) ||
        (parsed->wdev && parsed->wdev != (((uint64_t)index << 32) | 1u)))
        return -LINUX_ENODEV;
    if (!task_ns_capable(sched_current_task(), b->net_ns ? b->net_ns->user_ns : NULL, CAP_NET_ADMIN))
        return -LINUX_EPERM;
    struct net_wlan_key_request *key = &parsed->key;
    if (!(parsed->seen & (1u << WLAN_KEY_INDEX))) return -LINUX_EINVAL;
    bool has_type = parsed->seen & (1u << WLAN_KEY_TYPE);
    if (parsed->type > 1 || key->mode > 2) return -LINUX_EOPNOTSUPP;
    static const uint8_t empty[6], broadcast[6] = {255,255,255,255,255,255};
    if (parsed->has_mac) {
        if (!__builtin_memcmp(key->peer, empty, 6)) return -LINUX_EINVAL;
        if ((key->peer[0] & 1u) && __builtin_memcmp(key->peer, broadcast, 6)) return -LINUX_EINVAL;
        key->pairwise = !(key->peer[0] & 1u);
    }
    if (has_type && parsed->type != key->pairwise) return -LINUX_EINVAL;
    if (key->index > 5 || (key->pairwise && key->index)) return -LINUX_EOPNOTSUPP;
    bool data = parsed->seen & (1u << WLAN_KEY_DATA);
    bool cipher = parsed->seen & (1u << WLAN_KEY_CIPHER);
    bool sequence = parsed->seen & (1u << WLAN_KEY_SEQUENCE);
    bool default_key = parsed->seen & (1u << WLAN_KEY_DEFAULT);
    bool default_mgmt = parsed->seen & (1u << WLAN_KEY_DEFAULT_MGMT);
    if (body->cmd == 11) {
        if (!data || !cipher || key->key_length != 16 || default_key || default_mgmt)
            return -LINUX_EINVAL;
        if (key->cipher != 0x000fac04u && key->cipher != 0x000fac06u)
            return -LINUX_EOPNOTSUPP;
        if ((key->cipher == 0x000fac06u) != (key->index >= 4) ||
            (key->cipher == 0x000fac06u && key->pairwise) || key->default_types)
            return -LINUX_EINVAL;
        key->operation = NET_WLAN_KEY_INSTALL;
    } else {
        if (data || cipher || sequence) return -LINUX_EINVAL;
        if (body->cmd == 12) {
            if (default_key || default_mgmt || key->mode || key->default_types) return -LINUX_EINVAL;
            if (!iface->wlan->association) return -LINUX_ENOENT;
            key->operation = NET_WLAN_KEY_REMOVE;
        } else {
            if (default_key == default_mgmt || key->pairwise || key->mode) return -LINUX_EOPNOTSUPP;
            if (default_mgmt != (key->index >= 4)) return -LINUX_EINVAL;
            key->operation = default_mgmt ? NET_WLAN_KEY_DEFAULT_MGMT : NET_WLAN_KEY_DEFAULT;
        }
    }
    if (key->pairwise && __builtin_memcmp(key->peer, iface->wlan->connected.network.bssid, 6))
        return -LINUX_ENOENT;
    return nl_wlan_key_submit(b, h, iface, key);
}

/** @copydoc nl80211_key_request */
int nl80211_key_request(struct nl_builder *b, const struct nlmsghdr *h)
{
    struct wlan_key_parse parsed = {0};
    int rc = key_parse(h, &parsed);
    if (!rc) rc = key_admit(b, h, &parsed);
    volatile uint8_t *bytes = (void *)&parsed;
    for (uint32_t offset = 0; offset < sizeof(parsed); ++offset) bytes[offset] = 0;
    return rc;
}
