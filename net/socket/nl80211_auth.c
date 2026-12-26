/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_wlan.h>
#include <reliefnt/sched.h>
#include <reliefnt/user_namespace.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include "netlink_internal.h"

/** @brief Borrowed, checked attributes of one management/external-auth command. */
struct wlan_auth_parse {
    struct net_wlan_auth_request request;
    uint64_t wdev, seen[5];
    uint32_t ifindex, phy;
    uint16_t frame_type, match_length;
    const uint8_t *bssid, *ssid, *match;
    uint8_t ssid_length;
    bool no_cck;
};

/** @brief Test presence independently of a scalar's valid zero value.
 * @param parsed Checked attribute map. @param type Linux attribute ID below 320.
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
    case 1: destination = &parsed->phy; size = sizeof(parsed->phy); break;
    case 3: destination = &parsed->ifindex; size = sizeof(parsed->ifindex); break;
    case 38: destination = &parsed->request.frequency; size = sizeof(uint32_t); break;
    case 51:
        if (length < 30 || length > NET_WLAN_IE_MAX) return -LINUX_EINVAL;
        parsed->request.frame = data;
        parsed->request.length = length;
        return 0;
    case 52:
        if (!length || length > NET_WLAN_SSID_MAX) return -LINUX_EINVAL;
        parsed->ssid = data;
        parsed->ssid_length = (uint8_t)length;
        return 0;
    case 72: destination = &parsed->request.status; size = sizeof(uint16_t); break;
    case 85:
        parsed->request.has_pmkid = true;
        destination = parsed->request.pmkid; size = sizeof(parsed->request.pmkid); break;
    case 91:
        if (length > NET_WLAN_IE_MAX - 24) return -LINUX_EINVAL;
        parsed->match = data;
        parsed->match_length = (uint16_t)length;
        return 0;
    case 101: destination = &parsed->frame_type; size = sizeof(uint16_t); break;
    case 135:
        parsed->no_cck = true;
        return length ? -LINUX_EINVAL : 0;
    case 142:
        parsed->request.no_ack = true;
        return length ? -LINUX_EINVAL : 0;
    case 153: destination = &parsed->wdev; size = sizeof(parsed->wdev); break;
    case 245:
        if (length != 6) return -LINUX_EINVAL;
        parsed->bssid = data;
        return 0;
    default: return -LINUX_EOPNOTSUPP;
    }
    if (length != size) return -LINUX_EINVAL;
    __builtin_memcpy(destination, data, size);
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
        if (remaining < NLA_HDRLEN) return -LINUX_EINVAL;
        const struct nlattr *attr = (const void *)((const uint8_t *)h + offset);
        unsigned type = attr->nla_type & NLA_TYPE_MASK;
        if (attr->nla_len < NLA_HDRLEN || attr->nla_len > remaining) return -LINUX_EINVAL;
        if (type >= 320) return -LINUX_EOPNOTSUPP;
        if (auth_has(parsed, type)) return -LINUX_EINVAL;
        bool selector = type == 1 || type == 3 || type == 153;
        bool allowed = selector ||
            (body->cmd == 58 && (type == 91 || type == 101)) ||
            (body->cmd == 59 && (type == 38 || type == 51 || type == 135 || type == 142)) ||
            (body->cmd == 127 && (type == 52 || type == 72 || type == 85 || type == 245));
        if (!allowed) return -LINUX_EOPNOTSUPP;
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
    if ((h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP) return -LINUX_EINVAL;
    struct wlan_auth_parse parsed = {0};
    int rc = auth_parse(h, &parsed);
    if (rc) return rc;
    uint32_t index = parsed.ifindex ? parsed.ifindex : (uint32_t)(parsed.wdev >> 32);
    struct net_interface *iface = net_interface_get(b->net_ns, index);
    if (!iface || !iface->wlan || (parsed.phy && parsed.phy != index) ||
        (parsed.wdev && parsed.wdev != (((uint64_t)index << 32) | 1u))) return -LINUX_ENODEV;
    if (!task_ns_capable(sched_current_task(), b->net_ns ? b->net_ns->user_ns : NULL, CAP_NET_ADMIN))
        return -LINUX_EPERM;
    const struct genlmsghdr *body = (const void *)(h + 1);
    if (body->cmd == 58) {
        if (!auth_has(&parsed, 91) || !auth_has(&parsed, 101)) return -LINUX_EINVAL;
        if (parsed.frame_type != 0xb0 && parsed.frame_type != 0xd0) return -LINUX_EOPNOTSUPP;
        if (parsed.frame_type == 0xb0 &&
            !(iface->wlan->capabilities.security & NET_WLAN_SECURITY_SAE)) return -LINUX_EOPNOTSUPP;
        return nl_wlan_register_frame(b, index, parsed.frame_type, parsed.match, parsed.match_length);
    }
    if (!(iface->wlan->capabilities.security & NET_WLAN_SECURITY_SAE)) return -LINUX_EOPNOTSUPP;
    if (!iface->wlan->external_auth) return -LINUX_ENOTCONN;
    const struct net_wlan_target *peer = &iface->wlan->authenticating.network;
    if (body->cmd == 127) {
        if (!auth_has(&parsed, 72) || !parsed.bssid) return -LINUX_EINVAL;
        if (__builtin_memcmp(parsed.bssid, peer->bssid, 6) ||
            (parsed.ssid && (parsed.ssid_length != peer->ssid_len ||
             __builtin_memcmp(parsed.ssid, peer->ssid, peer->ssid_len)))) return -LINUX_ENOENT;
        if (parsed.request.status && parsed.request.has_pmkid) return -LINUX_EINVAL;
        parsed.request.operation = NET_WLAN_AUTH_STATUS;
    } else {
        if (!parsed.request.frame) return -LINUX_EINVAL;
        if (!parsed.request.no_ack || (parsed.no_cck && peer->frequency < 2500))
            return -LINUX_EOPNOTSUPP;
        parsed.request.operation = NET_WLAN_AUTH_TRANSMIT;
        uint32_t start = b->used;
        struct genlmsghdr *reply = nl_begin(b, NL80211_FAMILY, 0, h->nlmsg_seq, sizeof(*reply));
        if (!reply) return -LINUX_ENOBUFS;
        *reply = (struct genlmsghdr){.cmd = 59, .version = 1};
        const uint64_t cookie = 0;
        rc = nl_attr(b, start, 88, &cookie, sizeof(cookie));
        if (rc) return rc;
    }
    return net_wlan_auth_submit(iface, &parsed.request);
}
