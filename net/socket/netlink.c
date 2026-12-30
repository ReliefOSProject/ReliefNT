/* SPDX-License-Identifier: Apache-2.0 */
#include "filter.h"
#include <linux/string.h>
#include <reliefnt/devfs.h>
/* Netlink state is owned by the ordinary kernel execution context. */
#include <reliefnt/netlink.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net.h>
#include <reliefnt/net_device.h>
#include <reliefnt/net_interface.h>
#include <net/net_namespace.h>
#include <reliefnt/net_nexthop.h>
#include <linux/proc_ns.h>
#include <linux/pid_namespace.h>
#include <linux/user_namespace.h>
#include <linux/futex.h>
#include <reliefnt/heap.h>
#include <reliefnt/export.h>
#include <reliefnt/sched.h>
#include <reliefnt/socket_usercopy.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/time.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/wait.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/genetlink.h>
#include <linux/if.h>
#include <linux/ipv6_route.h>
#include <linux/neighbour.h>
#include <linux/nexthop.h>
#include <linux/poll.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/cfg80211.h>
#ifdef CONFIG_CFG80211
#include "../wireless/core.h"
#endif
#include "netlink_internal.h"

/* Dump data and its terminal NLMSG_DONE use separate, bounded datagrams.
 * A linked registry has no artificial process/socket count limit. */
#define NL_MESSAGE_MAX 8192u
#define NL_BUFFER_DEFAULT (8u * NL_MESSAGE_MAX)
#define NL_BUFFER_REQUEST_MAX 65536u
#define NL_SNDBUF_MIN 4608u
#define NL_RCVBUF_MIN 2304u
#define NL_UEVENT_KERNEL_GROUP 1u
#define NL_UEVENT_UDEV_GROUP 2u
#define NL_UEVENT_GROUPS (NL_UEVENT_KERNEL_GROUP | NL_UEVENT_UDEV_GROUP)
#define NL_CTRL_NOTIFY_GROUP 16u
#ifdef CONFIG_CFG80211
#define NL_WLAN_GROUPS ((1ULL << (NL80211_SCAN_GROUP - 1)) | \
                       (1ULL << (NL80211_MLME_GROUP - 1)) | \
                       (1ULL << (NL80211_CONFIG_GROUP - 1)))
#else
#define NL_WLAN_GROUPS 0
#endif
#define NL_GENERIC_GROUPS ((1ULL << (NL_CTRL_NOTIFY_GROUP - 1)) | NL_WLAN_GROUPS)
struct netlink_message {
    struct netlink_message *next;
    uint32_t length, groups, port;
    struct ucred credentials;
    uint8_t data[];
};
struct netlink_socket {
    struct netlink_socket *next;
    struct net *net_ns; /* Owned creating scope, independent of the FD holder. */
    struct netlink_message *head, *tail;
    struct socket_filter *filter;
    struct nl_deferred_key *keys;
    struct nl_wlan_registration *registrations;
    uint32_t port, queued_bytes;
    uint64_t groups;
    uint32_t sndbuf, rcvbuf;
    int type, protocol;
    bool bound, connected, overrun, passcred;
    bool pktinfo, memberships_initialized, cap_ack, ext_ack, no_enobufs;
    bool reuse_address; /* Socket option state; port ownership is unchanged. */
};
static struct netlink_socket *netlink_sockets;
#ifdef CONFIG_CFG80211
/** @brief Socket-owned key ACK reservation and bounded original Linux request. */
struct nl_deferred_key {
    struct nl_deferred_key *next;
    struct netlink_message *reply;
    uint64_t token;
    uint32_t ifindex;
    struct nlmsghdr request;
    uint8_t payload[];
};

/** @brief Socket-owned copied 802.11 management-body subscription. */
struct nl_wlan_registration {
    struct nl_wlan_registration *next;
    uint32_t ifindex;
    uint16_t type, length;
    uint8_t match[];
};

/** @copydoc nl_wlan_register_frame */
int nl_wlan_register_frame(struct nl_builder *b, uint32_t ifindex, uint16_t type,
                              const uint8_t *match, uint16_t length)
{
    if (!b->socket || !ifindex || (!match && length) || length > IEEE80211_MAX_DATA_LEN - 24)
        return -LINUX_EINVAL;
    for (struct netlink_socket *socket = netlink_sockets; socket; socket = socket->next) {
        if (socket->net_ns != b->net_ns || socket->protocol != NETLINK_GENERIC) continue;
        for (const struct nl_wlan_registration *entry = socket->registrations; entry; entry = entry->next) {
            unsigned common = length < entry->length ? length : entry->length;
            if (entry->ifindex == ifindex && entry->type == type &&
                (!common || !__builtin_memcmp(entry->match, match, common))) return -LINUX_EALREADY;
        }
    }
    struct nl_wlan_registration *entry = kernel_malloc(sizeof(*entry) + length);
    if (!entry) return -LINUX_ENOMEM;
    *entry = (struct nl_wlan_registration){
        .next = b->socket->registrations, .ifindex = ifindex, .type = type, .length = length,
    };
    if (length) __builtin_memcpy(entry->match, match, length);
    b->socket->registrations = entry;
    return 0;
}
#endif
static uint32_t netlink_auto_port = 0x80000000u;
static uint64_t netlink_ino;
#include <linux/kobject.h>
atomic64_t uevent_seqnum = ATOMIC64_INIT(0);
struct nl_link_state {
    uint32_t index, mtu, peer_index;
    uint32_t address, mask, broadcast;
    struct net_ipv4_address_state policy;
    char name[NET_IF_NAME_LEN];
    uint8_t mac[6];
    uint8_t addr_gen_mode;
    bool up, active, wireless, dormant;
};
/** @brief Change baseline borrowed from a namespace's retained route subscribers. */
struct nl_snapshot {
    struct nl_snapshot *next;
    struct net *net_ns;
    struct net_ipv6_address *addresses;
    struct net_ipv6_route *routes;
    struct net_ipv4_route *routes4;
    struct nl_link_state *links;
    uint32_t address_count, route_count, route4_count, link_count;
};
static struct nl_snapshot *nl_snapshots;
#define NL_EVENT_GROUPS (RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV4_ROUTE | \
                         RTMGRP_IPV6_IFADDR | RTMGRP_IPV6_ROUTE)
#define NL_ROUTE_GROUPS ((1ULL << RTNLGRP_MAX) - 1)

/** @brief Resolve the netlink socket attached to an open description.
 * @param file Borrowed OFD. @return State or NULL for another kind. */
static struct netlink_socket *nl_socket(const struct task_file *file)
{ return file && file->kind == TASK_FILE_KIND_NETLINK ? (void *)(uintptr_t)file->aux : NULL; }

/** @brief Check receive capacity without underflow after a buffer shrink.
 * @param s Borrowed socket under execution ownership.
 * @param bytes Required queue charge, including multipart reservations.
 * @return True when the entire reservation fits. Existing messages stay queued.
 */
static bool nl_queue_room(const struct netlink_socket *s, uint32_t bytes)
{
    return bytes <= s->rcvbuf && s->queued_bytes <= s->rcvbuf - bytes;
}

/** @brief Free an unpublished or detached netlink datagram chain.
 * @param message Owned first datagram, or NULL. No receive accounting is changed.
 */
static void nl_messages_free(struct netlink_message *message)
{
    while (message) {
        struct netlink_message *next = message->next;
        kernel_free(message);
        message = next;
    }
}

/** @copydoc nl_next_datagram */
int nl_next_datagram(struct nl_builder *b)
{
    if (!b->socket || !b->completion || b->completion->length || !b->used ||
        !nl_queue_room(b->socket, NL_MESSAGE_MAX))
        return -LINUX_ENOBUFS;
    struct netlink_message *next = kernel_malloc(sizeof(*next) + NL_MESSAGE_MAX);
    if (!next) return -LINUX_ENOMEM;
    *next = (struct netlink_message){0};
    b->socket->queued_bytes += NL_MESSAGE_MAX;
    b->reserved += NL_MESSAGE_MAX;
    b->message->length = b->used;
    b->message->next = next;
    b->message = next;
    b->used = 0;
    return 0;
}

/** @brief Compute the receive-buffer charge for a queued datagram.
 * @param s Borrowed recipient socket.
 * @param length Stored payload length after socket filtering.
 * @return Actual uevent allocation size or the bounded route/control message slot.
 */
static uint32_t nl_message_charge(const struct netlink_socket *s, uint32_t length)
{
    if (s->protocol == NETLINK_KOBJECT_UEVENT)
        return sizeof(struct netlink_message) + length;
    return NL_MESSAGE_MAX;
}

/** @brief Test a nonzero port against bound endpoints in the creating scope.
 * @param port Proposed ID. @param except Socket excluded from the comparison.
 * @return True when another socket in the same namespace and protocol owns it. */
static bool nl_port_used(uint32_t port, const struct netlink_socket *except)
{
    for (struct netlink_socket *s = netlink_sockets; s; s = s->next)
        if (s != except && s->net_ns == except->net_ns &&
            s->protocol == except->protocol && s->bound && s->port == port)
            return true;
    return false;
}

/** @brief Assign a kernel-chosen port unique in an unbound OFD's creating scope.
 * @param s Socket. @param task Current task. @return Zero or ENOSPC. */
static int nl_autobind(struct netlink_socket *s, const struct task_struct *task)
{
    if (s->bound) return 0;
    uint32_t candidate = task ? task->pid : 0;
    if (!candidate || nl_port_used(candidate, s)) {
        uint32_t start = netlink_auto_port;
        do {
            candidate = netlink_auto_port++;
            if (!netlink_auto_port) netlink_auto_port = 0x80000000u;
            if (candidate && !nl_port_used(candidate, s)) break;
        } while (netlink_auto_port != start);
        if (!candidate || nl_port_used(candidate, s)) return -LINUX_ENOSPC;
    }
    s->port = candidate;
    s->bound = true;
    return 0;
}

/** @brief Begin an aligned reply in the bounded staging datagram.
 * @param b Builder. @param type Message type. @param flags Netlink flags.
 * @param seq Request sequence. @param body Body length. @return Writable body or NULL. */
void *nl_begin(struct nl_builder *b, uint16_t type, uint16_t flags, uint32_t seq, uint32_t body)
{
    uint32_t size = NLMSG_ALIGN(sizeof(struct nlmsghdr) + body);
    if (size > NL_MESSAGE_MAX - b->used) return NULL;
    struct nlmsghdr *header = (void *)(b->message->data + b->used);
    __builtin_memset(header, 0, size);
    *header = (struct nlmsghdr){.nlmsg_len = sizeof(*header) + body,
        .nlmsg_type = type, .nlmsg_flags = flags, .nlmsg_seq = seq, .nlmsg_pid = b->port};
    b->used += size;
    return header + 1;
}

/** @brief Append one aligned attribute to the last reply.
 * @param b Builder. @param start Start offset of its message. @param type Attribute ID.
 * @param data Borrowed bytes. @param length Value length. @return Zero or ENOBUFS. */
int nl_attr(struct nl_builder *b, uint32_t start, uint16_t type, const void *data, uint32_t length)
{
    uint32_t size = RTA_ALIGN(sizeof(struct rtattr) + length);
    if (size > NL_MESSAGE_MAX - b->used || length > UINT16_MAX - sizeof(struct rtattr))
        return -LINUX_ENOBUFS;
    struct rtattr *a = (void *)(b->message->data + b->used);
    __builtin_memset(a, 0, size);
    a->rta_len = (uint16_t)(sizeof(*a) + length);
    a->rta_type = type;
    if (length) __builtin_memcpy(a + 1, data, length);
    b->used += size;
    ((struct nlmsghdr *)(void *)(b->message->data + start))->nlmsg_len = b->used - start;
    return 0;
}

#ifdef CONFIG_CFG80211
/** @copydoc nl_nest_end */
void nl_nest_end(struct nl_builder *b, uint32_t offset)
{
    struct nlattr *outer = (void *)(b->message->data + offset);
    outer->nla_len = (uint16_t)(b->used - offset);
}
#endif

/** @brief Emit success or failure with the original request header.
 * @param b Builder. @param request Checked original request. @param error Native negative errno.
 * @return Zero or ENOBUFS. CAP_ACK omits the body, EXT_ACK identifies the
 * failing field by its byte offset in the original message. */
static int nl_error(struct nl_builder *b, const struct nlmsghdr *request, int error)
{
    const struct netlink_ext_ack *ack = b->socket && b->socket->ext_ack ? b->extack : NULL;
    bool capped = !error || (b->socket && b->socket->cap_ack);
    u32 start = b->used;
    u32 extra = capped ? 0 : request->nlmsg_len - sizeof(*request);
    u16 flags = capped ? NLM_F_CAPPED : 0;
    struct nlmsgerr *reply = nl_begin(b, NLMSG_ERROR, flags, request->nlmsg_seq, sizeof(*reply) + extra);
    if (!reply) return -ENOBUFS;
    reply->error = error;
    reply->msg = *request;
    if (extra) memcpy(reply + 1, request + 1, extra);
    if (!ack) return 0;
    u32 attrs_start = b->used;
    int rc = 0;
    if (ack->_msg)
        rc = nl_attr(b, start, NLMSGERR_ATTR_MSG, ack->_msg, strlen(ack->_msg) + 1);
    if (!rc && ack->cookie_len && ack->cookie_len <= sizeof(ack->cookie))
        rc = nl_attr(b, start, NLMSGERR_ATTR_COOKIE, ack->cookie, ack->cookie_len);
    if (!rc && error && ack->bad_attr) {
        uintptr_t pos = (uintptr_t)ack->bad_attr - (uintptr_t)request;
        if (pos <= request->nlmsg_len - sizeof(struct nlattr)) {
            u32 offset = pos;
            rc = nl_attr(b, start, NLMSGERR_ATTR_OFFS, &offset, sizeof(offset));
        }
    }
    if (!rc && error && ack->miss_type) {
        u32 type = ack->miss_type;
        rc = nl_attr(b, start, NLMSGERR_ATTR_MISS_TYPE, &type, sizeof(type));
    }
    if (b->used != attrs_start) {
        struct nlmsghdr *h = (void *)(b->message->data + start);
        h->nlmsg_flags |= NLM_F_ACK_TLVS;
    }
    return rc;
}

#ifdef CONFIG_CFG80211
/** @brief Retire an unpublished key ACK and erase its copied secret attributes.
 * @param key Owned pending request. Queue accounting belongs to its caller.
 */
static void nl_key_free(struct nl_deferred_key *key)
{
    kernel_free(key->reply);
    memzero_explicit(&key->request, key->request.nlmsg_len);
    kernel_free(key);
}

/** @copydoc nl_wlan_key_submit */
int nl_wlan_key_submit(struct nl_builder *b, const struct nlmsghdr *h,
                        struct net_interface *iface, struct cfg80211_key *request)
{
    struct netlink_socket *socket = b->socket;
    if (h->nlmsg_len > 1024u) return -LINUX_EMSGSIZE;
    if (!socket || !nl_queue_room(socket, NL_MESSAGE_MAX)) return -LINUX_ENOBUFS;
    struct nl_deferred_key *key = kernel_malloc(sizeof(*key) + h->nlmsg_len - sizeof(*h));
    if (!key) return -LINUX_ENOMEM;
    *key = (struct nl_deferred_key){.ifindex = iface->index};
    __builtin_memcpy(&key->request, h, h->nlmsg_len);
    key->reply = kernel_malloc(sizeof(*key->reply) + NL_MESSAGE_MAX);
    if (!key->reply) { nl_key_free(key); return -LINUX_ENOMEM; }
    *key->reply = (struct netlink_message){0};
    int rc = cfg80211_key_submit(iface->wlan, request);
    if (rc) { nl_key_free(key); return rc; }
    key->token = request->token;
    key->next = socket->keys;
    socket->keys = key;
    socket->queued_bytes += NL_MESSAGE_MAX;
    return NL_REQUEST_DEFERRED;
}

/** @copydoc netlink_wlan_key_complete */
void netlink_wlan_key_complete(struct net *ns, uint32_t ifindex, uint64_t token, int error)
{
    for (struct netlink_socket *socket = netlink_sockets; socket; socket = socket->next) {
        if (socket->net_ns != ns) continue;
        struct nl_deferred_key **slot = &socket->keys;
        while (*slot && ((*slot)->token != token || (*slot)->ifindex != ifindex)) slot = &(*slot)->next;
        struct nl_deferred_key *key = *slot;
        if (!key) continue;
        *slot = key->next;
        bool publish = error || (key->request.nlmsg_flags & NLM_F_ACK);
        struct nl_builder reply = {.message = key->reply, .port = socket->port, .socket = socket};
        if (publish && !nl_error(&reply, &key->request, error)) {
            struct netlink_message *message = key->reply;
            message->length = socket_filter_run(socket->filter, message->data, reply.used);
            if (message->length) {
                if (socket->tail) socket->tail->next = message;
                else socket->head = message;
                socket->tail = message;
                key->reply = NULL;
                kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_NETLINK,
                                                (uintptr_t)socket, POLLIN);
                kernel_poll_readiness_notify();
            }
        }
        if (key->reply) socket->queued_bytes -= NL_MESSAGE_MAX;
        nl_key_free(key);
        return;
    }
}
#endif

/** @brief Terminate a multipart dump with its native status word.
 * @param b Builder. @param seq Request sequence. @return Zero or ENOBUFS. */
int nl_done(struct nl_builder *b, uint32_t seq)
{
    /* Match Linux route dumps: a reader that finishes scanning a data datagram
     * early must still receive the terminator on its next recv. */
    if (!b->completion) return -LINUX_ENOBUFS;
    struct nl_builder end = {.message=b->completion,.port=b->port};
    int32_t *status = nl_begin(&end, NLMSG_DONE, NLM_F_MULTI, seq, sizeof(*status));
    if (!status) return -LINUX_ENOBUFS;
    *status = 0;
    b->completion->length = end.used;
    return 0;
}

/** @brief Convert a lifetime deadline into Linux seconds remaining.
 * @param until Absolute milliseconds or UINT64_MAX. @return Remaining seconds. */
static uint32_t nl_lifetime(uint64_t until)
{
    if (until == UINT64_MAX) return UINT32_MAX;
    uint64_t now = time_uptime_ms();
    if (until <= now) return 0;
    uint64_t remaining = until - now;
    uint64_t seconds = remaining / 1000u + !!(remaining % 1000u);
    return seconds >= UINT32_MAX ? UINT32_MAX - 1u : (uint32_t)seconds;
}

/** @brief Convert Linux lifetime seconds to an absolute deadline.
 * @param seconds Lifetime or UINT32_MAX for infinity. @return Deadline in milliseconds. */
static uint64_t nl_deadline(uint32_t seconds)
{
    if (seconds == UINT32_MAX) return UINT64_MAX;
    uint64_t now = time_uptime_ms(), delta = (uint64_t)seconds * 1000u;
    return now >= UINT64_MAX - delta ? UINT64_MAX - 1u : now + delta;
}

/** @brief Count contiguous high bits of an IPv4 host-order mask.
 * @param mask IPv4 mask. @return Prefix length. */
static uint8_t nl_prefix4(uint32_t mask)
{
    uint8_t count = 0;
    while (mask & 0x80000000u) { ++count; mask <<= 1; }
    return count;
}

/** @brief Emit one interface from a copied link state.
 * @param b Builder. @param seq Sequence.
 * @param multi Multipart flag. @param type Native event. @param link Copied link.
 * @return Zero or ENOBUFS. Emits the captured IPv6 address-generation mode. */
static int nl_link_snapshot(struct nl_builder *b, uint32_t seq, bool multi,
                            uint16_t type, const struct nl_link_state *link)
{
    uint32_t index = link->index;
    uint32_t start = b->used;
    struct ifinfomsg *m = nl_begin(b, type, multi ? NLM_F_MULTI : 0, seq, sizeof(*m));
    if (!m) return -LINUX_ENOBUFS;
    m->ifi_index = index;
    m->ifi_type = index == 1 ? 772 : 1; /* ARPHRD_LOOPBACK / ARPHRD_ETHER */
    m->ifi_flags = index == 1 ? IFF_UP | IFF_LOOPBACK | IFF_RUNNING | 0x10000u :
        IFF_BROADCAST | IFF_MULTICAST | (link->up ? IFF_UP : 0) |
        (link->up && link->active && !link->dormant ? IFF_RUNNING : 0) |
        (link->dormant ? 0x20000u : 0) |
        (link->active ? 0x10000u : 0);
    if (index == NET_IF_LOOPBACK && !link->up) m->ifi_flags = IFF_LOOPBACK;
    m->ifi_change = UINT32_MAX;
    uint8_t zero[6] = {0}, broadcast[6] = {255,255,255,255,255,255};
    if (nl_attr(b,start,IFLA_IFNAME,link->name,__builtin_strlen(link->name)+1) ||
        nl_attr(b,start,IFLA_MTU,&link->mtu,sizeof(link->mtu)) ||
        nl_attr(b,start,IFLA_ADDRESS,index == 1 ? zero : link->mac,6) ||
        nl_attr(b,start,IFLA_BROADCAST,index == 1 ? zero : broadcast,6)) return -LINUX_ENOBUFS;
    if (link->wireless) {
        uint8_t carrier = link->active;
        uint8_t operstate = !link->up || !link->active ? 2 : link->dormant ? 5 : 6;
        if (nl_attr(b, start, IFLA_CARRIER, &carrier, sizeof(carrier)) ||
            nl_attr(b, start, IFLA_OPERSTATE, &operstate, sizeof(operstate))) return -LINUX_ENOBUFS;
    }
    if (link->peer_index) {
        const struct {
            struct rtattr kind;
            char value[8];
        } info = {.kind = {.rta_len = RTA_LENGTH(5), .rta_type = IFLA_INFO_KIND}, .value = "veth"};
        uint8_t carrier = link->active;
        uint8_t operstate = !link->up ? 2 : link->active ? 6 : 3;
        if (nl_attr(b, start, IFLA_LINK, &link->peer_index, sizeof(link->peer_index)) ||
            nl_attr(b, start, IFLA_LINKINFO | NLA_F_NESTED, &info, sizeof(info)) ||
            nl_attr(b, start, IFLA_CARRIER, &carrier, sizeof(carrier)) ||
            nl_attr(b, start, IFLA_OPERSTATE, &operstate, sizeof(operstate))) return -LINUX_ENOBUFS;
        if (seq) {
            struct net_proc_counters counters;
            net_interface_counters(b->net_ns, index, &counters);
            uint64_t stats[25] = {counters.rx_packets, counters.tx_packets,
                counters.rx_bytes, counters.tx_bytes, counters.rx_errors,
                counters.tx_errors, counters.rx_drops};
            if (nl_attr(b, start, IFLA_STATS64, stats, sizeof(stats))) return -LINUX_ENOBUFS;
        }
    }
    struct {
        struct rtattr family, mode;
        uint8_t value, padding[3];
    } ipv6 = {
        .family = {.rta_len = sizeof(ipv6), .rta_type = AF_INET6 | NLA_F_NESTED},
        .mode = {.rta_len = sizeof(struct rtattr) + 1, .rta_type = IFLA_INET6_ADDR_GEN_MODE},
        .value = link->addr_gen_mode};
    return nl_attr(b, start, IFLA_AF_SPEC | NLA_F_NESTED, &ipv6, sizeof(ipv6));
}

static int nl_read_link(struct net *ns, uint32_t index, struct nl_link_state *link)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return -LINUX_ENODEV;
    *link = (struct nl_link_state){
        .index = index, .mtu = net_interface_mtu(iface),
        .peer_index = iface->peer ? iface->peer->index : 0,
        .address = iface->config.local_ip, .mask = iface->config.subnet_mask,
        .broadcast = iface->broadcast, .policy = iface->ipv4_address,
        .up = iface->up,
    };
    if (!net_interface_name(ns, index, link->name)) return -LINUX_ENODEV;
    int mode;
    int rc = net_ipv6_control_get(ns, index, NET_IPV6_ADDR_GEN_MODE, &mode);
    if (rc) return rc;
    link->addr_gen_mode = (uint8_t)mode;
    if (index != NET_IF_LOOPBACK) {
        if (iface->peer) {
            link->active = net_interface_carrier(ns, index);
            __builtin_memcpy(link->mac, iface->mac, sizeof(link->mac));
        } else {
            struct netdev_identity info = {0};
            netdev_get_info(index, &info);
            link->active = info.active != 0;
            __builtin_memcpy(link->mac, info.mac, sizeof(link->mac));
        }
    }
    if (iface->wlan) {
        link->wireless = true;
        link->active = iface->wlan->connected;
        link->dormant = iface->up && link->active && netif_dormant(iface->wlan->netdev);
    }
    return 0;
}

/** @brief Emit a live interface with current hardware state. */
static int nl_link(struct nl_builder *b, uint32_t seq, int index, bool multi)
{
    struct nl_link_state link;
    int rc = nl_read_link(b->net_ns, (uint32_t)index, &link);
    return rc ? rc : nl_link_snapshot(b, seq, multi, RTM_NEWLINK, &link);
}

/** @brief Emit a copied IPv4 address even after its interface has been detached.
 * @param b Builder. @param seq Sequence. @param link Copied interface and address.
 * @param type NEWADDR or DELADDR. @param multi Multipart flag.
 * @return Zero or ENOBUFS. */
static int nl_address4(struct nl_builder *b, uint32_t seq, const struct nl_link_state *link,
                       uint16_t type, bool multi)
{
    uint32_t start = b->used, ip = __builtin_bswap32(link->address);
    uint32_t br = __builtin_bswap32(link->broadcast), index = link->index;
    const struct net_ipv4_address_state *policy = &link->policy;
    uint32_t flags = policy->flags;
    if (!policy->valid_until || policy->valid_until == UINT64_MAX) flags |= IFA_F_PERMANENT;
    else flags &= ~IFA_F_PERMANENT;
    struct ifa_cacheinfo cache = {
        .ifa_prefered = flags & IFA_F_DEPRECATED ? 0 :
            nl_lifetime(policy->preferred_until ? policy->preferred_until : UINT64_MAX),
        .ifa_valid = nl_lifetime(policy->valid_until ? policy->valid_until : UINT64_MAX),
    };
    struct ifaddrmsg *m = nl_begin(b, type, multi ? NLM_F_MULTI : 0, seq, sizeof(*m));
    if (!m) return -LINUX_ENOBUFS;
    *m = (struct ifaddrmsg){.ifa_family=AF_INET,.ifa_prefixlen=nl_prefix4(link->mask),.ifa_flags=(uint8_t)flags,
        .ifa_scope=index==1 ? RT_SCOPE_HOST : policy->scope,.ifa_index=index};
    if (nl_attr(b,start,IFA_ADDRESS,&ip,4) || nl_attr(b,start,IFA_LOCAL,&ip,4) ||
        nl_attr(b,start,IFA_FLAGS,&flags,sizeof(flags)) ||
        nl_attr(b,start,IFA_CACHEINFO,&cache,sizeof(cache)) ||
        (policy->metric && nl_attr(b,start,IFA_RT_PRIORITY,&policy->metric,4)) ||
        nl_attr(b,start,IFA_LABEL,link->name,__builtin_strlen(link->name)+1) ||
        (index!=NET_IF_LOOPBACK && nl_attr(b,start,IFA_BROADCAST,&br,4))) return -LINUX_ENOBUFS;
    return 0;
}

/** @brief Emit one copied IPv6 address including flags and remaining lifetimes.
 * @param b Builder. @param seq Request sequence. @param a Snapshot. @param type Event type.
 * @param multi Multipart flag. @return Zero or errno. */
static int nl_address6(struct nl_builder *b, uint32_t seq, const struct net_ipv6_address *a,
                       uint16_t type, bool multi)
{
    uint32_t start = b->used;
    struct ifaddrmsg *m = nl_begin(b, type, multi ? NLM_F_MULTI : 0, seq, sizeof(*m));
    if (!m) return -LINUX_ENOBUFS;
    *m = (struct ifaddrmsg){.ifa_family=AF_INET6,.ifa_prefixlen=(uint8_t)a->prefix_length,
        .ifa_flags=(uint8_t)a->flags,.ifa_scope=(uint8_t)a->scope,.ifa_index=a->ifindex};
    struct ifa_cacheinfo cache = {.ifa_prefered=nl_lifetime(a->preferred_until),
                                   .ifa_valid=nl_lifetime(a->valid_until)};
    if (nl_attr(b,start,IFA_ADDRESS,&a->address,16) ||
        nl_attr(b,start,IFA_FLAGS,&a->flags,4) || nl_attr(b,start,IFA_CACHEINFO,&cache,sizeof(cache)) ||
        (a->route_metric && nl_attr(b,start,IFA_RT_PRIORITY,&a->route_metric,4)))
        return -LINUX_ENOBUFS;
    return 0;
}

/** @brief Emit one IPv6 route with its destination, interface and gateway.
 * @param b Builder. @param seq Sequence. @param route Snapshot. @param type Event type.
 * @param multi Multipart flag. @return Zero or errno. */
static int nl_route6(struct nl_builder *b, uint32_t seq, const struct net_ipv6_route *route,
                     uint16_t type, bool multi)
{
    uint32_t start = b->used;
    struct rtmsg *m = nl_begin(b, type, multi ? NLM_F_MULTI : 0, seq, sizeof(*m));
    if (!m) return -LINUX_ENOBUFS;
    static const struct in6_addr zero;
    bool gateway = __builtin_memcmp(&route->gateway,&zero,sizeof(zero)) != 0;
    *m = (struct rtmsg){.rtm_family=AF_INET6,.rtm_dst_len=(uint8_t)route->prefix_length,
        .rtm_table=RT_TABLE_MAIN,.rtm_protocol=route->protocol ? route->protocol :
            (route->flags & RTF_ADDRCONF) ? RTPROT_RA : RTPROT_BOOT,
        .rtm_scope=gateway ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK,.rtm_type=RTN_UNICAST,
        .rtm_flags=route->onlink ? RTNH_F_ONLINK : 0};
    if ((route->prefix_length && nl_attr(b,start,RTA_DST,&route->destination,16)) ||
        (route->nexthop_id ? nl_attr(b,start,RTA_NH_ID,&route->nexthop_id,4) :
            (nl_attr(b,start,RTA_OIF,&route->ifindex,4) ||
             (gateway && nl_attr(b,start,RTA_GATEWAY,&route->gateway,16)))) ||
        (__builtin_memcmp(&route->preferred_source,&zero,16) &&
            nl_attr(b,start,RTA_PREFSRC,&route->preferred_source,16)) ||
        nl_attr(b,start,RTA_PREF,&route->preference,1) ||
        nl_attr(b,start,RTA_PRIORITY,&route->metric,4)) return -LINUX_ENOBUFS;
    if (route->valid_until != UINT64_MAX) {
        uint32_t seconds = nl_lifetime(route->valid_until);
        if (nl_attr(b,start,RTA_EXPIRES,&seconds,4)) return -LINUX_ENOBUFS;
    }
    return 0;
}

/** @brief Emit a copied IPv4 route for a dump or multicast notification.
 * @param b Builder. @param seq Sequence. @param route Host-order route snapshot.
 * @param type NEWROUTE or DELROUTE. @param multi Multipart flag.
 * @return Zero or ENOBUFS. */
static int nl_route4(struct nl_builder *b, uint32_t seq, const struct net_ipv4_route *route,
                     uint16_t type, bool multi)
{
    uint32_t start=b->used, dst=__builtin_bswap32(route->destination);
    uint32_t gw=__builtin_bswap32(route->gateway);
    uint32_t source=__builtin_bswap32(route->preferred_source);
    uint8_t prefix=nl_prefix4(route->mask);
    struct rtmsg *m=nl_begin(b,type,multi ? NLM_F_MULTI : 0,seq,sizeof(*m));
    if (!m) return -LINUX_ENOBUFS;
    *m=(struct rtmsg){.rtm_family=AF_INET,.rtm_dst_len=prefix,.rtm_table=RT_TABLE_MAIN,
        .rtm_protocol=route->protocol ? route->protocol : RTPROT_KERNEL,.rtm_scope=route->scope,
        .rtm_type=RTN_UNICAST,.rtm_flags=route->onlink ? RTNH_F_ONLINK : 0};
    if ((prefix && nl_attr(b,start,RTA_DST,&dst,4)) ||
        (route->nexthop_id ? nl_attr(b,start,RTA_NH_ID,&route->nexthop_id,4) :
            (nl_attr(b,start,RTA_OIF,&route->ifindex,4) ||
             (route->gateway && nl_attr(b,start,RTA_GATEWAY,&gw,4)))) ||
        (source && nl_attr(b,start,RTA_PREFSRC,&source,4)) ||
        nl_attr(b,start,RTA_PRIORITY,&route->metric,4)) return -LINUX_ENOBUFS;
    return 0;
}

/** @brief Emit a copied standalone nexthop with its namespace-local ID.
 * @param b Builder. @param seq Sequence. @param value Borrowed copied state.
 * @param type NEWNEXTHOP or DELNEXTHOP. @param multi Multipart flag.
 * @return Zero or staging capacity error. No reference is retained. */
static int nl_nexthop(struct nl_builder *b, uint32_t seq, const struct net_nexthop *value,
                       uint16_t type, bool multi)
{
    uint32_t start = b->used;
    struct nhmsg *reply = nl_begin(b, type, multi ? NLM_F_MULTI : 0, seq, sizeof(*reply));
    if (!reply) return -LINUX_ENOBUFS;
    *reply = (struct nhmsg){.nh_family = value->family, .nh_scope = value->scope,
        .nh_protocol = value->protocol, .nh_flags = value->flags};
    if (nl_attr(b,start,NHA_ID,&value->id,4) || nl_attr(b,start,NHA_OIF,&value->ifindex,4))
        return -LINUX_ENOBUFS;
    if (value->family == AF_INET) {
        uint32_t gateway = __builtin_bswap32(value->gateway.ipv4);
        if (gateway && nl_attr(b,start,NHA_GATEWAY,&gateway,4)) return -LINUX_ENOBUFS;
    } else {
        static const struct in6_addr zero;
        if (__builtin_memcmp(&value->gateway.ipv6,&zero,16) &&
            nl_attr(b,start,NHA_GATEWAY,&value->gateway.ipv6,16)) return -LINUX_ENOBUFS;
    }
    return 0;
}

/** @brief Copy connected, default and explicit IPv4 routes in one network.
 * @param ns Borrowed scope. @param out Owned array output. @param count Element count output.
 * @return Zero or negative errno. Failure frees the candidate array. */
static int nl_routes4(struct net *ns, struct net_ipv4_route **out, uint32_t *count)
{
    *out = NULL;
    *count = net_ipv4_routes(ns, NULL, 0);
    if (!*count) return 0;
    if (*count > NL_MESSAGE_MAX / sizeof(**out)) return -LINUX_ENOBUFS;
    *out = kernel_malloc((size_t)*count * sizeof(**out));
    if (!*out) return -LINUX_ENOMEM;
    if (net_ipv4_routes(ns, *out, *count) > *count) {
        kernel_free(*out); *out = NULL;
        return -LINUX_EAGAIN;
    }
    return 0;
}

/** @brief Copy the current address snapshot without retaining protocol pointers.
 * @param ns Borrowed network, NULL for the initial network.
 * @param out Receives owned array or NULL. @param count Receives element count.
 * @return Zero or allocation/budget error. */
static int nl_addresses(struct net *ns, struct net_ipv6_address **out, uint32_t *count)
{
    *out = NULL; *count = net_ipv6_addresses(ns, NULL,0);
    if (!*count) return 0;
    if (*count > NL_MESSAGE_MAX / sizeof(**out)) return -LINUX_ENOBUFS;
    *out = kernel_malloc((size_t)*count * sizeof(**out));
    if (!*out) return -LINUX_ENOMEM;
    if (net_ipv6_addresses(ns, *out,*count) > *count) { kernel_free(*out); *out=NULL; return -LINUX_EAGAIN; }
    return 0;
}

/** @brief Copy the current route snapshot without retaining protocol pointers.
 * @param ns Borrowed network, NULL for the initial network.
 * @param out Receives owned array or NULL. @param count Receives element count.
 * @return Zero or allocation/budget error. */
static int nl_routes(struct net *ns, struct net_ipv6_route **out, uint32_t *count)
{
    *out = NULL; *count = net_ipv6_routes(ns, NULL,0);
    if (!*count) return 0;
    if (*count > NL_MESSAGE_MAX / sizeof(**out)) return -LINUX_ENOBUFS;
    *out = kernel_malloc((size_t)*count * sizeof(**out));
    if (!*out) return -LINUX_ENOMEM;
    if (net_ipv6_routes(ns, *out,*count) > *count) { kernel_free(*out); *out=NULL; return -LINUX_EAGAIN; }
    return 0;
}

/** @brief Copy every live link for dumps and subsequent change detection.
 * @param ns Borrowed network, NULL for the initial network.
 * @param out Required owned snapshot output. @param count Required element count.
 * @return Zero or negative errno. Failure releases every candidate allocation.
 */
static int nl_links(struct net *ns, struct nl_link_state **out, uint32_t *count)
{
    *out = NULL; *count = 0;
    for (uint32_t index=net_interface_next(ns, 0);index;index=net_interface_next(ns, index)) ++*count;
    if (!*count) return 0;
    if (*count > NL_MESSAGE_MAX / sizeof(**out)) return -LINUX_ENOBUFS;
    struct nl_link_state *links=kernel_malloc((size_t)*count*sizeof(*links));
    if (!links) return -LINUX_ENOMEM;
    uint32_t used=0;
    for (uint32_t index=net_interface_next(ns, 0);index;index=net_interface_next(ns, index)) {
        if (used==*count) { kernel_free(links); return -LINUX_EAGAIN; }
        int rc = nl_read_link(ns, index, &links[used++]);
        if (rc) { kernel_free(links); return rc; }
    }
    *out=links; *count=used; return 0;
}

/** @brief Find a namespace's baseline under network execution ownership.
 * @param ns Borrowed scope, NULL for the initial network.
 * @return Borrowed snapshot, or NULL when no subscriber has established one. */
static struct nl_snapshot *nl_find_snapshot(struct net *ns)
{
    for (struct nl_snapshot *snapshot = nl_snapshots; snapshot; snapshot = snapshot->next)
        if (snapshot->net_ns == ns) return snapshot;
    return NULL;
}

/** @brief Release all arrays owned by one complete or partial route baseline.
 * @param snapshot Borrowed baseline container, preserved by this call. */
static void nl_free_snapshot_data(struct nl_snapshot *snapshot)
{
    kernel_free(snapshot->addresses);
    kernel_free(snapshot->routes);
    kernel_free(snapshot->routes4);
    kernel_free(snapshot->links);
}

/** @brief Capture all network state before publishing any baseline replacement.
 * @param snapshot Zero-initialized candidate with borrowed network scope.
 * @return Zero or negative errno. Failure releases all candidate allocations. */
static int nl_capture_snapshot(struct nl_snapshot *snapshot)
{
    struct net *ns = snapshot->net_ns;
    int rc = nl_addresses(ns, &snapshot->addresses, &snapshot->address_count);
    if (!rc) rc = nl_routes(ns, &snapshot->routes, &snapshot->route_count);
    if (!rc) rc = nl_routes4(ns, &snapshot->routes4, &snapshot->route4_count);
    if (!rc) rc = nl_links(ns, &snapshot->links, &snapshot->link_count);
    if (rc) nl_free_snapshot_data(snapshot);
    return rc;
}

/** @brief Retire a namespace's owned baseline after its last subscriber leaves.
 * @param ns Borrowed scope, still retained by the departing socket. */
static void nl_forget_snapshot(struct net *ns)
{
    struct nl_snapshot **slot = &nl_snapshots;
    while (*slot && (*slot)->net_ns != ns) slot = &(*slot)->next;
    if (!*slot) return;
    struct nl_snapshot *snapshot = *slot;
    *slot = snapshot->next;
    nl_free_snapshot_data(snapshot);
    kernel_free(snapshot);
}

/** @brief Capture a complete baseline before admitting a scope's first subscriber.
 * @param ns Borrowed creating network, retained by the prospective subscriber.
 * @return Zero or allocation error. Failure leaves the registry unchanged. */
static int nl_initial_snapshot(struct net *ns)
{
    if (nl_find_snapshot(ns)) return 0;
    struct nl_snapshot *snapshot = kernel_malloc(sizeof(*snapshot));
    if (!snapshot) return -LINUX_ENOMEM;
    *snapshot = (struct nl_snapshot){.net_ns = ns};
    int rc = nl_capture_snapshot(snapshot);
    if (rc) {
        kernel_free(snapshot);
        return rc;
    }
    snapshot->next = nl_snapshots;
    nl_snapshots = snapshot;
    return 0;
}

/** @brief Release an unused baseline while a departing socket still pins its scope.
 * @param ns Borrowed scope. Other namespaces' subscribers are independent. */
static void nl_forget_unsubscribed(struct net *ns)
{
    for (struct netlink_socket *s = netlink_sockets; s; s = s->next)
        if (s->net_ns == ns && s->protocol == NETLINK_ROUTE && s->groups) return;
    nl_forget_snapshot(ns);
}

/** @brief Change membership transactionally, retaining an initialized query bitmap.
 * Route subscribers share a baseline within their creating network.
 * @param s Subscriber. @param groups New Linux group mask. @return Zero or errno. */
static int nl_set_groups(struct netlink_socket *s, uint64_t groups)
{
    if (s->protocol == NETLINK_GENERIC) {
        if (groups & ~NL_GENERIC_GROUPS) return -LINUX_EINVAL;
        s->groups = groups;
        s->memberships_initialized |= groups != 0;
        return 0;
    }
    if (s->protocol == NETLINK_KOBJECT_UEVENT) {
        if (groups & ~NL_UEVENT_GROUPS)
            return -LINUX_EOPNOTSUPP;
        s->groups = groups;
        s->memberships_initialized |= groups != 0;
        return 0;
    }
    if (groups & ~NL_ROUTE_GROUPS) return -LINUX_EOPNOTSUPP;
    if (groups) { int rc=nl_initial_snapshot(s->net_ns); if (rc) return rc; }
    s->groups=groups;
    s->memberships_initialized |= groups != 0;
    if (!groups) nl_forget_unsubscribed(s->net_ns);
    return 0;
}

/** @brief Report notification loss only to subscribers in the affected network.
 * @param ns Borrowed network scope. @param group Linux multicast group bit. */
static void nl_overrun(struct net *ns, uint32_t group)
{
    for (struct netlink_socket *s=netlink_sockets;s;s=s->next)
        if (!s->no_enobufs && s->net_ns == ns && s->protocol == NETLINK_ROUTE && (s->groups & group)) {
            s->overrun=true;
            kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_NETLINK,
                                            (uintptr_t)s, POLLERR);
        }
    kernel_poll_readiness_notify();
}

/** @brief Filter and queue one datagram with its source metadata.
 * @param s Recipient. @param port Source netlink port (zero for kernel).
 * @param group Destination group bit, or zero for unicast.
 * @param data Validated datagram. @param length Original length.
 * @param credentials Sender's credential snapshot, or NULL for kernel.
 * @return Queued length, zero if filtered, or negative errno.
 */
static int nl_queue_datagram(struct netlink_socket *s, uint32_t port, uint32_t group,
                             const void *data, uint32_t length, const struct ucred *credentials)
{
    uint32_t admitted = socket_filter_run(s->filter, data, length);
    if (!admitted)
        return 0;
    uint32_t charge = nl_message_charge(s, admitted);
    if (!nl_queue_room(s, charge))
        return -LINUX_EAGAIN;
    struct netlink_message *message = kernel_malloc(sizeof(*message) + admitted);
    if (!message)
        return -LINUX_ENOBUFS;
    *message = (struct netlink_message){.length = admitted, .groups = group, .port = port};
    if (credentials)
        message->credentials = *credentials;
    __builtin_memcpy(message->data, data, admitted);
    if (s->tail)
        s->tail->next = message;
    else
        s->head = message;
    s->tail = message;
    s->queued_bytes += charge;
    kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_NETLINK,
                                    (uintptr_t)s, POLLIN);
    return (int)admitted;
}

/** @brief Fan out within the sender's retained scope, reporting queue overruns.
 * Untagged global device events reach networks owned by the initial user
 * namespace. Route notifications use the explicit network scope.
 * @param ns Borrowed destination scope, matching sender when provided.
 * @param protocol Netlink protocol. @param group Linux group bit.
 * @param data Validated datagram. @param length Datagram length.
 * @param sender Sending socket, excluded from fanout, or NULL for kernel.
 * @param credentials Sender's credential snapshot, or NULL for kernel.
 * @param global_device_event Whether this untagged device event spans networks
 * owned by the initial user namespace.
 */
static void nl_multicast(struct net *ns, int protocol, uint32_t group, const void *data, uint32_t length,
                         const struct netlink_socket *sender, const struct ucred *credentials,
                         bool global_device_event)
{
    bool notified = false;
    for (struct netlink_socket *s = netlink_sockets; s; s = s->next) {
        if (s == sender || s->protocol != protocol || !(s->groups & group))
            continue;
        if (global_device_event) {
            if (s->net_ns && s->net_ns->user_ns)
                continue;
        } else if (s->net_ns != ns) {
            continue;
        }
        int result = nl_queue_datagram(s, sender ? sender->port : 0, group, data, length, credentials);
        if (result < 0 && !s->no_enobufs) {
            s->overrun = true;
            kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_NETLINK,
                                            (uintptr_t)s, POLLERR);
        }
        notified |= result != 0;
    }
    if (notified)
        kernel_poll_readiness_notify();
}

#ifdef CONFIG_CFG80211
/** @brief Select the socket that owns an external-auth start or matching RX prefix.
 * @param iface Scoped live station. @param event Validated provider event.
 * @return Borrowed bound socket or NULL. Prefix overlap is excluded at registration.
 */
static struct netlink_socket *nl_wlan_recipient(const struct net_interface *iface,
                                                const struct cfg80211_event *event)
{
    for (struct netlink_socket *socket = netlink_sockets; socket; socket = socket->next) {
        if (socket->net_ns != iface->net_ns || socket->protocol != NETLINK_GENERIC || !socket->bound)
            continue;
        if (event->type == NL80211_CMD_EXTERNAL_AUTH) {
            if (socket->port == iface->wlan->conn_owner_nlportid) return socket;
            continue;
        }
        if (event->ie_len < 24) continue;
        uint16_t type = event->data[0] & 0xfcu;
        for (const struct nl_wlan_registration *entry = socket->registrations; entry; entry = entry->next)
            if (entry->ifindex == iface->index && entry->type == type &&
                entry->length <= event->ie_len - 24 &&
                (!entry->length || !__builtin_memcmp(entry->match, event->data + 24, entry->length)))
                return socket;
    }
    return NULL;
}

/** @copydoc netlink_wlan_event */
int netlink_wlan_event(const struct net_interface *iface, const struct cfg80211_event *event)
{
    struct netlink_message *message = kernel_malloc(sizeof(*message) + NL_MESSAGE_MAX);
    if (!message) return -ENOMEM;
    struct nl_builder builder = {.message = message};
    uint32_t group;
    int rc = nl80211_event(&builder, iface, event, &group);
    if (!rc) {
        if (event->type == NL80211_CMD_EXTERNAL_AUTH || event->type == NL80211_CMD_FRAME) {
            struct netlink_socket *socket = nl_wlan_recipient(iface, event);
            if (!socket) rc = -ENOENT;
            else {
                rc = nl_queue_datagram(socket, 0, 0, message->data, builder.used, NULL);
                if (rc < 0 && !socket->no_enobufs) {
                    socket->overrun = true;
                    kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_NETLINK,
                                                    (uintptr_t)socket, POLLERR);
                }
                if (rc) kernel_poll_readiness_notify();
                if (rc > 0) rc = 0;
            }
        } else {
            nl_multicast(iface->net_ns, NETLINK_GENERIC, 1u << (group - 1), message->data, builder.used,
                         NULL, NULL, false);
        }
    }
    kernel_free(message);
    return rc;
}
#endif

/** @brief Encode one kobject event with an explicit network delivery policy.
 * @param ns Destination network. @param global Whether initial-user networks receive it.
 * @param action Kobject action. @param devpath Canonical path.
 * @param subsystem Subsystem name. @param properties NUL-separated properties.
 * @param length Property bytes, copied synchronously under execution ownership.
 */
static void nl_uevent(struct net *ns,bool global,const char *action,
                       const char *devpath,const char *subsystem,
                       const char *properties,uint32_t length)
{
    /* Linux UEVENT_BUFFER_SIZE. A full power_supply event can exceed 512 bytes. */
    char payload[2048];
    struct text_stream stream = {.buffer = payload, .capacity = sizeof(payload)};
    text_string(&stream, action);
    text_string(&stream, "@");
    text_string(&stream, devpath);
    text_bytes(&stream, "\0ACTION=", sizeof("\0ACTION=") - 1);
    text_string(&stream, action);
    text_bytes(&stream, "\0DEVPATH=", sizeof("\0DEVPATH=") - 1);
    text_string(&stream, devpath);
    text_bytes(&stream, "\0SUBSYSTEM=", sizeof("\0SUBSYSTEM=") - 1);
    text_string(&stream, subsystem);
    text_bytes(&stream, "", 1);
    text_bytes(&stream, properties, length);
    text_string(&stream, "SEQNUM=");
    text_unsigned(&stream, atomic64_inc_return(&uevent_seqnum));
    text_bytes(&stream, "", 1);
    if (stream.position <= sizeof(payload))
        nl_multicast(ns, NETLINK_KOBJECT_UEVENT, NL_UEVENT_KERNEL_GROUP,
                     payload, stream.written, NULL, NULL, global);
}

/** @copydoc netlink_broadcast_uevent */
void netlink_broadcast_uevent(const void *datagram, uint32_t length)
{
    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, NL_UEVENT_KERNEL_GROUP,
                 datagram, length, NULL, NULL, true);
}

/** @copydoc netlink_uevent_change */
void netlink_uevent_change(const char *devpath,const char *subsystem,
                           const char *properties,uint32_t length)
{
    devtmpfs_notify();
    netlink_uevent_device("change",devpath,subsystem,properties,length);
}
EXPORT_SYMBOL(netlink_uevent_change);

/** @copydoc netlink_uevent_device */
void netlink_uevent_device(const char *action,const char *devpath,const char *subsystem,
                           const char *properties,uint32_t length)
{
    nl_uevent(NULL,true,action,devpath,subsystem,properties,length);
}

/** @copydoc netlink_uevent_network */
void netlink_uevent_network(struct net *ns,const char *action,
                            const char *devpath,const char *subsystem,
                            const char *properties,uint32_t length)
{
    nl_uevent(ns,false,action,devpath,subsystem,properties,length);
}

/** @brief Compare address identity independently of its mutable flags/lifetime.
 * @param a First snapshot. @param b Second snapshot. @return True for the same address. */
static bool nl_same_address(const struct net_ipv6_address *a,const struct net_ipv6_address *b)
{ return a->ifindex==b->ifindex && !__builtin_memcmp(&a->address,&b->address,16); }

/** @brief Compare all exposed state of the same address.
 * @param a First snapshot. @param b Second snapshot. @return True if unchanged. */
static bool nl_equal_address(const struct net_ipv6_address *a,const struct net_ipv6_address *b)
{
    return nl_same_address(a,b) && a->prefix_length==b->prefix_length && a->flags==b->flags &&
        a->scope==b->scope && a->route_metric==b->route_metric &&
        a->preferred_until==b->preferred_until && a->valid_until==b->valid_until;
}

/** @brief Compare a route's table identity.
 * @param a First snapshot. @param b Second snapshot. @return True for the same route. */
static bool nl_same_route(const struct net_ipv6_route *a,const struct net_ipv6_route *b)
{
    return a->ifindex==b->ifindex && a->prefix_length==b->prefix_length &&
        !__builtin_memcmp(&a->destination,&b->destination,16) &&
        !__builtin_memcmp(&a->gateway,&b->gateway,16);
}

/** @brief Compare all exposed state of the same route.
 * @param a First snapshot. @param b Second snapshot. @return True if unchanged. */
static bool nl_equal_route(const struct net_ipv6_route *a,const struct net_ipv6_route *b)
{
    return nl_same_route(a,b) && a->metric==b->metric && a->flags==b->flags &&
        a->valid_until==b->valid_until && a->nexthop_id==b->nexthop_id &&
        a->protocol==b->protocol && a->preference==b->preference && a->onlink==b->onlink &&
        !__builtin_memcmp(&a->preferred_source,&b->preferred_source,16);
}

/** @brief Compare all exported IPv4 route fields, including priority.
 * @param a First copied route. @param b Second copied route.
 * @return True when the route records are equal. */
static bool nl_equal_route4(const struct net_ipv4_route *a, const struct net_ipv4_route *b)
{
    return a->destination == b->destination && a->mask == b->mask &&
        a->gateway == b->gateway && a->ifindex == b->ifindex &&
        a->metric == b->metric && a->flags == b->flags &&
        a->preferred_source == b->preferred_source && a->nexthop_id == b->nexthop_id &&
        a->protocol == b->protocol && a->scope == b->scope && a->onlink == b->onlink;
}

/** @brief Queue a bounded namespace-scoped event for its subscribed OFDs.
 * @param ns Borrowed network, NULL for the initial network.
 * @param group Linux group bit. @param type Message type. @param value Copied address,
 * route or interface snapshot according to group. */
static void nl_publish(struct net *ns, uint32_t group,uint16_t type,const void *value)
{
    bool interested=false;
    for (struct netlink_socket *s=netlink_sockets;s;s=s->next)
        if (s->net_ns == ns && s->protocol == NETLINK_ROUTE && (s->groups & group)) { interested=true; break; }
    if (!interested) return;
    struct netlink_message *message=kernel_malloc(sizeof(*message)+NL_MESSAGE_MAX);
    if (!message) { nl_overrun(ns, group); return; }
    struct nl_builder b={.message=message,.net_ns=ns};
    int rc;
    switch (group) {
    case RTMGRP_IPV4_IFADDR: rc = nl_address4(&b, 0, value, type, false); break;
    case RTMGRP_IPV4_ROUTE: rc = nl_route4(&b, 0, value, type, false); break;
    case RTMGRP_IPV6_IFADDR: rc = nl_address6(&b, 0, value, type, false); break;
    case RTMGRP_IPV6_ROUTE: rc = nl_route6(&b, 0, value, type, false); break;
    case (1u << (RTNLGRP_NEXTHOP - 1)): rc = nl_nexthop(&b, 0, value, type, false); break;
    default: rc = nl_link_snapshot(&b, 0, false, type, value); break;
    }
    if (rc) { kernel_free(message); nl_overrun(ns, group); return; }
    nl_multicast(ns, NETLINK_ROUTE, group, message->data, b.used, NULL, NULL, false);
    kernel_free(message);
}

/** @copydoc netlink_nexthop_changed */
void netlink_nexthop_changed(struct net *ns, const struct net_nexthop *value,
                             bool remove)
{
    nl_publish(ns, 1u << (RTNLGRP_NEXTHOP - 1),
        remove ? RTM_DELNEXTHOP : RTM_NEWNEXTHOP, value);
}

/** @brief Render a checked standalone nexthop lookup or filtered multipart dump.
 * @param b Request builder. @param h Complete GETNEXTHOP request.
 * @return Zero or negative errno. Requires execution ownership. */
static int nl_get_nexthop(struct nl_builder *b, const struct nlmsghdr *h);
static int nl_parse_attrs(const uint8_t *data, uint32_t length,
                          const struct rtattr **attrs, uint32_t slots);
static int nl_link_name(const struct rtattr *attr, char name[NET_IF_NAME_LEN]);

/** @copydoc netlink_network_changed */
void netlink_network_changed(struct net *ns)
{
    struct nl_snapshot *snapshot = nl_find_snapshot(ns);
    if (!snapshot) return;
    struct nl_snapshot next = {.net_ns = ns};
    int rc = nl_capture_snapshot(&next);
    if (rc) { nl_overrun(ns, NL_EVENT_GROUPS); return; }
    struct net_ipv6_address *addresses = next.addresses;
    struct net_ipv6_route *routes = next.routes;
    struct nl_link_state *links = next.links;
    uint32_t acount = next.address_count, rcount = next.route_count, lcount = next.link_count;
    for (uint32_t i = 0; i < snapshot->link_count; ++i) {
        const struct nl_link_state *old = &snapshot->links[i];
        bool found = false;
        for (uint32_t j = 0; j < lcount; ++j)
            if (old->index == links[j].index && old->address == links[j].address &&
                old->mask == links[j].mask) { found = true; break; }
        if (old->address && !found) nl_publish(ns, RTMGRP_IPV4_IFADDR, RTM_DELADDR, old);
    }
    for (uint32_t i = 0; i < lcount; ++i) {
        const struct nl_link_state *link = &links[i];
        bool same = false;
        for (uint32_t j = 0; j < snapshot->link_count; ++j) {
            const struct nl_link_state *old = &snapshot->links[j];
            if (old->index == link->index && old->address == link->address &&
                old->mask == link->mask && old->broadcast == link->broadcast &&
                old->policy.flags == link->policy.flags && old->policy.scope == link->policy.scope &&
                old->policy.metric == link->policy.metric &&
                old->policy.preferred_until == link->policy.preferred_until &&
                old->policy.valid_until == link->policy.valid_until &&
                !__builtin_strcmp(old->name, link->name)) { same = true; break; }
        }
        if (link->address && !same) nl_publish(ns, RTMGRP_IPV4_IFADDR, RTM_NEWADDR, link);
    }
    for (uint32_t i = 0; i < snapshot->route4_count; ++i) {
        bool found = false;
        for (uint32_t j = 0; j < next.route4_count; ++j)
            if (nl_equal_route4(&snapshot->routes4[i], &next.routes4[j])) { found = true; break; }
        if (!found) nl_publish(ns, RTMGRP_IPV4_ROUTE, RTM_DELROUTE, &snapshot->routes4[i]);
    }
    for (uint32_t i = 0; i < next.route4_count; ++i) {
        bool same = false;
        for (uint32_t j = 0; j < snapshot->route4_count; ++j)
            if (nl_equal_route4(&next.routes4[i], &snapshot->routes4[j])) { same = true; break; }
        if (!same) nl_publish(ns, RTMGRP_IPV4_ROUTE, RTM_NEWROUTE, &next.routes4[i]);
    }
    for (uint32_t i=0;i<snapshot->address_count;++i) {
        bool found=false;
        for (uint32_t j=0;j<acount;++j) if (nl_same_address(&snapshot->addresses[i],&addresses[j])) { found=true; break; }
        if (!found) nl_publish(ns, RTMGRP_IPV6_IFADDR,RTM_DELADDR,&snapshot->addresses[i]);
    }
    for (uint32_t i=0;i<acount;++i) {
        bool same=false;
        for (uint32_t j=0;j<snapshot->address_count;++j)
            if (nl_equal_address(&addresses[i],&snapshot->addresses[j])) { same=true; break; }
        if (!same) nl_publish(ns, RTMGRP_IPV6_IFADDR,RTM_NEWADDR,&addresses[i]);
    }
    for (uint32_t i=0;i<snapshot->route_count;++i) {
        bool found=false;
        for (uint32_t j=0;j<rcount;++j) if (nl_same_route(&snapshot->routes[i],&routes[j])) { found=true; break; }
        if (!found) nl_publish(ns, RTMGRP_IPV6_ROUTE,RTM_DELROUTE,&snapshot->routes[i]);
    }
    for (uint32_t i=0;i<rcount;++i) {
        bool same=false;
        for (uint32_t j=0;j<snapshot->route_count;++j)
            if (nl_equal_route(&routes[i],&snapshot->routes[j])) { same=true; break; }
        if (!same) nl_publish(ns, RTMGRP_IPV6_ROUTE,RTM_NEWROUTE,&routes[i]);
    }
    for (uint32_t i=0;i<snapshot->link_count;++i) {
        bool found=false;
        for (uint32_t j=0;j<lcount;++j) if (snapshot->links[i].index==links[j].index) { found=true; break; }
        if (!found) nl_publish(ns, RTMGRP_LINK,RTM_DELLINK,&snapshot->links[i]);
    }
    for (uint32_t i=0;i<lcount;++i) {
        const struct nl_link_state *old=NULL;
        for (uint32_t j=0;j<snapshot->link_count;++j)
            if (snapshot->links[j].index==links[i].index) { old=&snapshot->links[j]; break; }
        if (!old || old->up!=links[i].up || old->active!=links[i].active ||
            old->dormant!=links[i].dormant ||
            old->mtu!=links[i].mtu || old->peer_index!=links[i].peer_index ||
            old->addr_gen_mode!=links[i].addr_gen_mode ||
            __builtin_memcmp(old->mac,links[i].mac,sizeof(old->mac)) ||
            __builtin_strcmp(old->name,links[i].name))
            nl_publish(ns, RTMGRP_LINK,RTM_NEWLINK,&links[i]);
    }
    nl_free_snapshot_data(snapshot);
    next.next = snapshot->next;
    *snapshot = next;
}

/** @copydoc netlink_ipv6_changed */
void netlink_ipv6_changed(struct net *ns)
{
    netlink_network_changed(ns);
}

/** @brief Append one copied neighbor with its address and available link-layer mapping.
 * @param b Scoped reply builder. @param seq Request sequence.
 * @param family IPv4 or IPv6. @param ifindex Owning interface.
 * @param state Linux NUD state. @param address Borrowed network-order address.
 * @param mac Borrowed six-byte mapping, zero bytes when unresolved.
 * @return Zero or ENOBUFS. The caller discards partial replies on error.
 */
static int nl_neighbor(struct nl_builder *b, uint32_t seq, uint8_t family,
                        uint32_t ifindex, uint16_t state, const void *address,
                        const uint8_t mac[6])
{
    uint32_t start = b->used;
    struct ndmsg *reply = nl_begin(b, RTM_NEWNEIGH, NLM_F_MULTI, seq, sizeof(*reply));
    if (!reply) return -LINUX_ENOBUFS;
    *reply = (struct ndmsg){.ndm_family = family, .ndm_ifindex = (int32_t)ifindex,
        .ndm_state = state, .ndm_type = RTN_UNICAST};
    static const uint8_t zero[6];
    if (nl_attr(b, start, NDA_DST, address, family == AF_INET ? 4 : 16) ||
        (__builtin_memcmp(mac, zero, sizeof(zero)) &&
         nl_attr(b, start, NDA_LLADDR, mac, sizeof(zero)))) return -LINUX_ENOBUFS;
    return 0;
}

/** @brief Render actual ARP and NDP tables in the requesting socket's network.
 * @param b Scoped reply builder. @param h Checked multipart request.
 * @return Zero or negative errno. Allocation failure publishes no partial table.
 * Bridge FDB and proxy tables are empty because their objects are unsupported.
 */
static int nl_dump_neighbors(struct nl_builder *b, const struct nlmsghdr *h)
{
    uint32_t payload = h->nlmsg_len - sizeof(*h);
    if (!payload) return -LINUX_EINVAL;
    struct ndmsg request = {0};
    __builtin_memcpy(&request, h + 1, payload < sizeof(request) ? payload : sizeof(request));
    if (request.ndm_family != AF_UNSPEC && request.ndm_family != AF_INET &&
        request.ndm_family != AF_INET6 && request.ndm_family != AF_BRIDGE)
        return -LINUX_EAFNOSUPPORT;
    if (request.ndm_ifindex < 0) return -LINUX_EINVAL;
    if (request.ndm_family == AF_BRIDGE || (request.ndm_flags & NTF_PROXY))
        return nl_done(b, h->nlmsg_seq);
    int rc = 0;
    if (request.ndm_family != AF_INET6) {
        uint32_t count = net_ipv4_neighbors(b->net_ns, NULL, 0);
        if (count > NL_MESSAGE_MAX / sizeof(struct net_ipv4_neighbor)) return -LINUX_ENOBUFS;
        struct net_ipv4_neighbor *entries = count ? kernel_malloc((size_t)count * sizeof(*entries)) : NULL;
        if (count && !entries) return -LINUX_ENOMEM;
        uint32_t copied = net_ipv4_neighbors(b->net_ns, entries, count);
        if (copied > count) rc = -LINUX_EAGAIN;
        count = copied;
        for (uint32_t i = 0; i < count && !rc; ++i) {
            if (request.ndm_ifindex && (uint32_t)request.ndm_ifindex != entries[i].ifindex) continue;
            uint32_t address = __builtin_bswap32(entries[i].address);
            rc = nl_neighbor(b, h->nlmsg_seq, AF_INET, entries[i].ifindex,
                             NUD_STALE, &address, entries[i].mac);
        }
        kernel_free(entries);
        if (rc) return rc;
    }
    if (request.ndm_family != AF_INET) {
        uint32_t count = net_ipv6_neighbors(b->net_ns, NULL, 0);
        if (count > NL_MESSAGE_MAX / sizeof(struct net_ipv6_neighbor)) return -LINUX_ENOBUFS;
        struct net_ipv6_neighbor *entries = count ? kernel_malloc((size_t)count * sizeof(*entries)) : NULL;
        if (count && !entries) return -LINUX_ENOMEM;
        uint32_t copied = net_ipv6_neighbors(b->net_ns, entries, count);
        if (copied > count) rc = -LINUX_EAGAIN;
        count = copied;
        for (uint32_t i = 0; i < count && !rc; ++i) {
            if (request.ndm_ifindex && (uint32_t)request.ndm_ifindex != entries[i].ifindex) continue;
            rc = nl_neighbor(b, h->nlmsg_seq, AF_INET6, entries[i].ifindex,
                             (uint16_t)entries[i].state, &entries[i].address, entries[i].mac);
        }
        kernel_free(entries);
        if (rc) return rc;
    }
    return nl_done(b, h->nlmsg_seq);
}

/** @brief Render scoped links, addresses, routes, neighbors and standalone nexthops.
 * @param b Builder. @param h Checked request. @return Zero or negative errno. */
static int nl_dump(struct nl_builder *b, const struct nlmsghdr *h)
{
    uint32_t payload = h->nlmsg_len - sizeof(*h);
    bool multi = (h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
    if (h->nlmsg_type == RTM_GETNEXTHOP) return nl_get_nexthop(b, h);
    if (h->nlmsg_type == RTM_GETLINK) {
        if (!payload || (!multi && payload < sizeof(struct ifinfomsg))) return -LINUX_EINVAL;
        struct ifinfomsg req={0};
        __builtin_memcpy(&req,h+1,payload < sizeof(req) ? payload : sizeof(req));
        if (req.ifi_family == AF_BRIDGE)
            return multi ? nl_done(b, h->nlmsg_seq) : -LINUX_EOPNOTSUPP;
        if (req.ifi_family != AF_UNSPEC && req.ifi_family != AF_PACKET &&
            req.ifi_family != AF_INET && req.ifi_family != AF_INET6) return -LINUX_EAFNOSUPPORT;
        if (!multi) {
            if (!req.ifi_index) {
                const struct rtattr *attrs[IFLA_NET_NS_FD + 1] = {0};
                int rc = nl_parse_attrs((const uint8_t *)(h + 1) + sizeof(req),
                    payload - sizeof(req), attrs, IFLA_NET_NS_FD + 1);
                if (rc) return rc;
                char name[NET_IF_NAME_LEN] = {0};
                rc = nl_link_name(attrs[IFLA_IFNAME], name);
                if (rc) return rc;
                req.ifi_index = net_interface_index(b->net_ns, name);
            }
            if (req.ifi_index <= 0) return -LINUX_ENODEV;
            return nl_link(b,h->nlmsg_seq,req.ifi_index,false);
        }
        for (uint32_t index=net_interface_next(b->net_ns, 0);index;index=net_interface_next(b->net_ns, index)) {
            int rc=nl_link(b,h->nlmsg_seq,(int)index,true); if (rc) return rc;
        }
        return nl_done(b,h->nlmsg_seq);
    }
    if (!multi) return -LINUX_EOPNOTSUPP;
    if (h->nlmsg_type == RTM_GETNEIGH) return nl_dump_neighbors(b, h);
    if (h->nlmsg_type == RTM_GETADDR) {
        if (!payload) return -LINUX_EINVAL;
        struct ifaddrmsg req={0};
        __builtin_memcpy(&req,h+1,payload < sizeof(req) ? payload : sizeof(req));
        if (req.ifa_family != AF_UNSPEC && req.ifa_family != AF_INET && req.ifa_family != AF_INET6)
            return -LINUX_EAFNOSUPPORT;
        int rc=0;
        if (req.ifa_family != AF_INET6) {
            for (uint32_t index=net_interface_next(b->net_ns, 0);index;index=net_interface_next(b->net_ns, index)) {
                struct reliefos_net_config config;
                if ((req.ifa_index && req.ifa_index!=index) ||
                    net_interface_get_config(b->net_ns, index,&config) || !config.local_ip) continue;
                struct net_interface *iface=net_interface_get(b->net_ns, index);
                struct nl_link_state address = {.index = index, .address = config.local_ip,
                    .mask = config.subnet_mask, .broadcast = iface ? iface->broadcast : 0,
                    .policy = iface ? iface->ipv4_address : (struct net_ipv4_address_state){0}};
                if (!net_interface_name(b->net_ns, index, address.name)) return -LINUX_ENODEV;
                rc=nl_address4(b,h->nlmsg_seq,&address,RTM_NEWADDR,true);
                if (rc) return rc;
            }
        }
        if (req.ifa_family != AF_INET) {
            struct net_ipv6_address *entries; uint32_t count;
            rc=nl_addresses(b->net_ns, &entries,&count); if (rc) return rc;
            for (uint32_t i=0; i<count && !rc; ++i)
                if (!req.ifa_index || req.ifa_index==entries[i].ifindex)
                    rc=nl_address6(b,h->nlmsg_seq,&entries[i],RTM_NEWADDR,true);
            kernel_free(entries); if (rc) return rc;
        }
        return nl_done(b,h->nlmsg_seq);
    }
    if (!payload) return -LINUX_EINVAL;
    struct rtmsg req={0};
    __builtin_memcpy(&req,h+1,payload < sizeof(req) ? payload : sizeof(req));
    if (req.rtm_family != AF_UNSPEC && req.rtm_family != AF_INET && req.rtm_family != AF_INET6)
        return -LINUX_EAFNOSUPPORT;
    int rc=0;
    if (req.rtm_family != AF_INET6) {
        uint32_t count;
        struct net_ipv4_route *entries;
        rc=nl_routes4(b->net_ns, &entries, &count); if (rc) return rc;
        for (uint32_t i=0;i<count && !rc;++i)
            rc=nl_route4(b,h->nlmsg_seq,&entries[i],RTM_NEWROUTE,true);
        kernel_free(entries); if (rc) return rc;
    }
    if (req.rtm_family != AF_INET) {
        struct net_ipv6_route *entries; uint32_t count;
        rc=nl_routes(b->net_ns, &entries,&count); if (rc) return rc;
        for (uint32_t i=0; i<count && !rc; ++i) rc=nl_route6(b,h->nlmsg_seq,&entries[i],RTM_NEWROUTE,true);
        kernel_free(entries); if (rc) return rc;
    }
    return nl_done(b,h->nlmsg_seq);
}

/** @brief Decode bounded attributes, accepting nested markers and rejecting duplicates.
 * @param data Attribute bytes. @param length Available bytes. @param attrs Output pointer table.
 * @param slots Table capacity. @return Zero or EINVAL for malformed/duplicate attributes. */
static int nl_parse_attrs(const uint8_t *data, uint32_t length,
                          const struct rtattr **attrs, uint32_t slots)
{
    while (length) {
        if (length < sizeof(struct rtattr)) return -LINUX_EINVAL;
        const struct rtattr *a=(const void *)data;
        if (a->rta_len < sizeof(*a) || a->rta_len > length) return -LINUX_EINVAL;
        uint32_t advance=RTA_ALIGN(a->rta_len);
        if (advance > length) return -LINUX_EINVAL;
        uint16_t type = a->rta_type & ~NLA_F_NESTED;
        if (type >= slots) return -LINUX_EOPNOTSUPP;
        if (attrs[type]) return -LINUX_EINVAL;
        attrs[type]=a;
        data+=advance; length-=advance;
    }
    return 0;
}

/** @brief Validate one optional fixed-size attribute and copy its value.
 * @param a Nullable attribute. @param out Writable destination. @param size Expected bytes.
 * @return Zero, or EINVAL for a size mismatch. */
static int nl_copy_attr(const struct rtattr *a, void *out, uint32_t size)
{
    if (!a) return 0;
    if (a->rta_len != sizeof(*a)+size) return -LINUX_EINVAL;
    __builtin_memcpy(out,a+1,size); return 0;
}

/** @brief Decode networkd's nested IPv6 link policy before applying mutations.
 * @param af Nullable AF_SPEC attribute. @param mode Required output, -1 if absent.
 * @return Zero, EINVAL for malformed input or EOPNOTSUPP for other policies.
 * Native-endian attributes accept optional NLA_F_NESTED markers.
 */
static int nl_link_addrgen(const struct rtattr *af, int *mode)
{
    *mode = -1;
    if (!af) return 0;
    const struct rtattr *families[AF_INET6 + 1] = {0};
    int rc = nl_parse_attrs((const void *)(af + 1), af->rta_len - sizeof(*af),
                            families, AF_INET6 + 1);
    if (rc) return rc;
    for (unsigned i = 0; i <= AF_INET6; ++i)
        if (families[i] && i != AF_INET6) return -LINUX_EOPNOTSUPP;
    const struct rtattr *ipv6 = families[AF_INET6];
    if (!ipv6) return 0;
    const struct rtattr *attrs[IFLA_INET6_ADDR_GEN_MODE + 1] = {0};
    rc = nl_parse_attrs((const void *)(ipv6 + 1), ipv6->rta_len - sizeof(*ipv6),
                        attrs, IFLA_INET6_ADDR_GEN_MODE + 1);
    if (rc) return rc;
    for (unsigned i = 0; i <= IFLA_INET6_ADDR_GEN_MODE; ++i)
        if (attrs[i] && i != IFLA_INET6_ADDR_GEN_MODE) return -LINUX_EOPNOTSUPP;
    if (attrs[IFLA_INET6_ADDR_GEN_MODE]) {
        uint8_t value;
        rc = nl_copy_attr(attrs[IFLA_INET6_ADDR_GEN_MODE], &value, sizeof(value));
        if (rc) return rc;
        *mode = value;
    }
    return 0;
}

/** @copydoc nl_get_nexthop */
static int nl_get_nexthop(struct nl_builder *b, const struct nlmsghdr *h)
{
    if (h->nlmsg_len < sizeof(*h)+sizeof(struct nhmsg)) return -LINUX_EINVAL;
    const struct nhmsg *req = (const void *)(h+1);
    if (req->nh_family != AF_UNSPEC && req->nh_family != AF_INET && req->nh_family != AF_INET6)
        return -LINUX_EAFNOSUPPORT;
    const struct rtattr *attrs[NHA_FDB+1] = {0};
    int rc = nl_parse_attrs((const uint8_t *)(req+1), h->nlmsg_len-sizeof(*h)-sizeof(*req),
                            attrs, NHA_FDB+1);
    if (rc) return rc;
    for (unsigned i=0;i<NHA_FDB+1;++i)
        if (attrs[i] && i!=NHA_ID && i!=NHA_OIF) return -LINUX_EOPNOTSUPP;
    uint32_t id=0, ifindex=0;
    if ((rc=nl_copy_attr(attrs[NHA_ID],&id,4)) ||
        (rc=nl_copy_attr(attrs[NHA_OIF],&ifindex,4))) return rc;
    bool dump = (h->nlmsg_flags & NLM_F_DUMP)==NLM_F_DUMP;
    if (!dump) {
        if (!id) return -LINUX_EINVAL;
        const struct net_nexthop *value = net_nexthop_get(b->net_ns,id);
        if (!value || (req->nh_family && req->nh_family!=value->family) ||
            (ifindex && ifindex!=value->ifindex)) return -LINUX_ENOENT;
        return nl_nexthop(b,h->nlmsg_seq,value,RTM_NEWNEXTHOP,false);
    }
    const struct net_nexthop *value;
    uint32_t after=0;
    while ((value=net_nexthop_next(b->net_ns,after))) {
        after=value->id;
        if ((id && id!=value->id) || (req->nh_family && req->nh_family!=value->family) ||
            (ifindex && ifindex!=value->ifindex)) continue;
        rc=nl_nexthop(b,h->nlmsg_seq,value,RTM_NEWNEXTHOP,true);
        if (rc) return rc;
    }
    return nl_done(b,h->nlmsg_seq);
}

/** @brief Apply an authorized standalone nexthop creation, replacement or deletion.
 * @param ns Borrowed creating network. @param h Checked native message.
 * @param remove Select deletion. @return Zero or negative errno.
 * Unsupported groups, encapsulation and blackholes leave routes unchanged. */
static int nl_change_nexthop(struct net *ns, const struct nlmsghdr *h, bool remove)
{
    if (h->nlmsg_len < sizeof(*h)+sizeof(struct nhmsg)) return -LINUX_EINVAL;
    const struct nhmsg *req = (const void *)(h+1);
    if (req->resvd) return -LINUX_EINVAL;
    const struct rtattr *attrs[NHA_FDB+1] = {0};
    int rc = nl_parse_attrs((const uint8_t *)(req+1), h->nlmsg_len-sizeof(*h)-sizeof(*req),
                            attrs,NHA_FDB+1);
    if (rc) return rc;
    for (unsigned i=0;i<NHA_FDB+1;++i)
        if (attrs[i] && i!=NHA_ID && i!=NHA_OIF && i!=NHA_GATEWAY) return -LINUX_EOPNOTSUPP;
    struct net_nexthop value = {.family=req->nh_family,.scope=req->nh_scope,
        .protocol=req->nh_protocol,.flags=req->nh_flags};
    if ((rc=nl_copy_attr(attrs[NHA_ID],&value.id,4))) return rc;
    if (remove) return net_nexthop_update(ns,&value,true,false,false);
    if ((rc=nl_copy_attr(attrs[NHA_OIF],&value.ifindex,4))) return rc;
    if (value.family==AF_INET) {
        rc=nl_copy_attr(attrs[NHA_GATEWAY],&value.gateway.ipv4,4);
        value.gateway.ipv4=__builtin_bswap32(value.gateway.ipv4);
    } else if (value.family==AF_INET6) {
        rc=nl_copy_attr(attrs[NHA_GATEWAY],&value.gateway.ipv6,16);
    } else return -LINUX_EAFNOSUPPORT;
    if (rc) return rc;
    bool replace=(h->nlmsg_flags & NLM_F_REPLACE)!=0 && !(h->nlmsg_flags & NLM_F_EXCL);
    return net_nexthop_update(ns,&value,false,replace,(h->nlmsg_flags & NLM_F_CREATE)!=0);
}

static int nl_link_name(const struct rtattr *attr, char name[NET_IF_NAME_LEN])
{
    if (!attr) return 0;
    uint32_t length = attr->rta_len - sizeof(*attr);
    const char *value = (const char *)(attr + 1);
    if (length > NET_IF_NAME_LEN) return -LINUX_EINVAL;
    for (unsigned i = 0; i < length; ++i) {
        name[i] = value[i];
        if (!value[i]) return 0;
    }
    return -LINUX_EINVAL;
}

/** @brief Find the target named by a native netns descriptor or visible PID. */
static int nl_link_target(struct net *source, const struct rtattr **attrs,
                          struct net **target)
{
    const struct rtattr *fd_attr = attrs[IFLA_NET_NS_FD];
    const struct rtattr *pid_attr = attrs[IFLA_NET_NS_PID];
    *target = source;
    if (!fd_attr && !pid_attr) return 0;
    if (fd_attr && pid_attr) return -LINUX_EINVAL;

    struct task_struct *task = sched_current_task();
    int32_t value;
    int rc = nl_copy_attr(fd_attr ? fd_attr : pid_attr, &value, sizeof(value));
    if (rc) return rc;
    if (fd_attr) {
        if (value < 0 || task_fd_descriptor_flags(task, value) < 0) return -LINUX_EBADF;
        const struct task_file *file = task_file_for_fd(task, value);
        if (!file || !proc_ns_file(&file->filp)) return -LINUX_EINVAL;
        struct ns_common *ns = get_proc_ns(file_inode(&file->filp));
        if (ns->ops != &netns_operations) return -LINUX_EINVAL;
        struct net *net = container_of(ns, struct net, ns);
        *target = net == &init_net ? NULL : net;
    } else {
        struct task_struct *owner = value > 0 ? pid_namespace_find_task(task->pid_ns, value, true) : NULL;
        if (!owner || owner->state == TASK_EXITED) return -LINUX_ESRCH;
        if (!owner->nsproxy) return -ESRCH;
        *target = owner->nsproxy->net_ns;
    }
    return task_ns_capable(task, *target ? (*target)->user_ns : NULL, CAP_NET_ADMIN) ?
        0 : -LINUX_EPERM;
}

static int nl_veth_config(struct net *source, const struct ifinfomsg *request,
                           const struct rtattr **attrs, const char *name,
                           struct net_veth_config *config)
{
    if (request->ifi_index < 0 || (request->ifi_change & ~IFF_UP)) return -LINUX_EINVAL;
    *config = (struct net_veth_config){
        .name = name && name[0] ? name : NULL,
        .index = (uint32_t)request->ifi_index,
        .up = (request->ifi_flags & IFF_UP) != 0,
    };
    int rc = nl_link_target(source, attrs, &config->net_ns);
    if (rc) return rc;
    rc = nl_copy_attr(attrs[IFLA_MTU], &config->mtu, sizeof(config->mtu));
    if (rc) return rc;
    if (attrs[IFLA_MTU] && !config->mtu) return -LINUX_EINVAL;
    if (attrs[IFLA_ADDRESS]) {
        if (attrs[IFLA_ADDRESS]->rta_len != RTA_LENGTH(6)) return -LINUX_EINVAL;
        config->mac = (const uint8_t *)(attrs[IFLA_ADDRESS] + 1);
    }
    return 0;
}

static int nl_create_veth(struct net *ns, const struct ifinfomsg *req,
                          const struct rtattr **attrs, const char *name)
{
    const struct rtattr *info = attrs[IFLA_LINKINFO];
    const struct rtattr *link[IFLA_INFO_DATA + 1] = {0};
    int rc = nl_parse_attrs((const void *)(info + 1), info->rta_len - sizeof(*info),
                            link, IFLA_INFO_DATA + 1);
    if (rc) return rc;
    const struct rtattr *kind = link[IFLA_INFO_KIND];
    if (!kind || kind->rta_len != RTA_LENGTH(5) || __builtin_memcmp(kind + 1, "veth", 5))
        return -LINUX_EOPNOTSUPP;
    struct net_veth_config first, second;
    rc = nl_veth_config(ns, req, attrs, name, &first);
    if (rc) return rc;

    const struct rtattr *data = link[IFLA_INFO_DATA];
    const struct rtattr *peer_data[VETH_INFO_PEER + 1] = {0};
    if (data) {
        rc = nl_parse_attrs((const void *)(data + 1), data->rta_len - sizeof(*data),
                            peer_data, VETH_INFO_PEER + 1);
        if (rc) return rc;
    }
    const struct rtattr *peer = peer_data[VETH_INFO_PEER];
    if (!peer) {
        second = (struct net_veth_config){.net_ns = first.net_ns, .mtu = first.mtu};
        return net_veth_create(&first, &second);
    }
    struct ifinfomsg peer_request;
    if (peer->rta_len < RTA_LENGTH(sizeof(peer_request))) return -LINUX_EINVAL;
    __builtin_memcpy(&peer_request, peer + 1, sizeof(peer_request));
    const uint8_t *peer_attrs = (const uint8_t *)(peer + 1) + sizeof(peer_request);
    const struct rtattr *peer_link[IFLA_NET_NS_FD + 1] = {0};
    rc = nl_parse_attrs(peer_attrs, peer->rta_len - RTA_LENGTH(sizeof(peer_request)),
                        peer_link, IFLA_NET_NS_FD + 1);
    if (rc) return rc;
    for (unsigned i = 0; i <= IFLA_NET_NS_FD; ++i)
        if (peer_link[i] && i != IFLA_IFNAME && i != IFLA_ADDRESS && i != IFLA_MTU &&
            i != IFLA_NET_NS_FD && i != IFLA_NET_NS_PID) return -LINUX_EOPNOTSUPP;
    char peer_name[NET_IF_NAME_LEN] = {0};
    rc = nl_link_name(peer_link[IFLA_IFNAME], peer_name);
    if (rc) return rc;
    rc = nl_veth_config(ns, &peer_request, peer_link, peer_name, &second);
    if (rc) return rc;
    return net_veth_create(&first, &second);
}

/** @brief Create, move, configure or delete a link in an authorized network. */
static int nl_change_link(struct net *ns, const struct nlmsghdr *h)
{
    if (h->nlmsg_len < sizeof(*h)+sizeof(struct ifinfomsg)) return -LINUX_EINVAL;
    struct ifinfomsg req;
    __builtin_memcpy(&req,h+1,sizeof(req));
    if (req.ifi_family!=AF_UNSPEC && req.ifi_family!=AF_PACKET &&
        req.ifi_family!=AF_INET && req.ifi_family!=AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (req.ifi_index<0) return -LINUX_EINVAL;
    if (req.ifi_change & ~IFF_UP) return -LINUX_EOPNOTSUPP;
    const struct rtattr *attrs[IFLA_NET_NS_FD + 1]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(req),
                          h->nlmsg_len-sizeof(*h)-sizeof(req),attrs,IFLA_NET_NS_FD + 1);
    if (rc) return rc;
    for (unsigned i=0;i<=IFLA_NET_NS_FD;++i)
        if (attrs[i] && i!=IFLA_IFNAME && i!=IFLA_MTU && i!=IFLA_AF_SPEC &&
            i!=IFLA_LINKINFO && i!=IFLA_ADDRESS && i!=IFLA_NET_NS_FD && i!=IFLA_NET_NS_PID)
            return -LINUX_EOPNOTSUPP;
    int addr_gen_mode;
    rc = nl_link_addrgen(attrs[IFLA_AF_SPEC], &addr_gen_mode);
    if (rc) return rc;
    uint32_t index=(uint32_t)req.ifi_index;
    char name[NET_IF_NAME_LEN]={0};
    rc = nl_link_name(attrs[IFLA_IFNAME], name);
    if (rc) return rc;
    if (h->nlmsg_type == RTM_NEWLINK && (h->nlmsg_flags & NLM_F_CREATE)) {
        if (!attrs[IFLA_LINKINFO] || addr_gen_mode >= 0) return -LINUX_EOPNOTSUPP;
        return nl_create_veth(ns, &req, attrs, name);
    }
    if (!index && name[0]) index = net_interface_index(ns, name);
    if (!index) return attrs[IFLA_IFNAME] ? -LINUX_ENODEV : -LINUX_EINVAL;
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return -LINUX_ENODEV;
    if (h->nlmsg_type == RTM_DELLINK) {
        if (attrs[IFLA_NET_NS_FD] || attrs[IFLA_NET_NS_PID]) return -LINUX_EINVAL;
        return net_veth_delete(iface);
    }
    if (attrs[IFLA_LINKINFO]) return -LINUX_EOPNOTSUPP;
    struct net *target;
    rc = nl_link_target(ns, attrs, &target);
    if (rc) return rc;
    if (target != ns) {
        if (attrs[IFLA_MTU] || attrs[IFLA_ADDRESS] || addr_gen_mode >= 0 || req.ifi_change)
            return -LINUX_EOPNOTSUPP;
        return net_veth_move(iface, target, req.ifi_index && name[0] ? name : NULL);
    }
    uint32_t mtu = net_interface_mtu(iface);
    uint8_t mac[6];
    rc = nl_copy_attr(attrs[IFLA_MTU], &mtu, sizeof(mtu));
    if (rc) return rc;
    rc = nl_copy_attr(attrs[IFLA_ADDRESS], mac, sizeof(mac));
    if (rc) return rc;
    if (attrs[IFLA_MTU]) {
        rc = net_interface_set_mtu(iface, mtu);
        if (rc) return rc;
    }
    if (attrs[IFLA_ADDRESS]) {
        rc = net_interface_set_mac(iface, mac);
        if (rc) return rc;
    }
    if (addr_gen_mode >= 0) {
        rc = net_ipv6_control_set(ns, index, NET_IPV6_ADDR_GEN_MODE, addr_gen_mode);
        if (rc) return rc;
    }
    if (req.ifi_index && name[0]) {
        rc=net_interface_rename(ns,index,name);
        if (rc) return rc;
    }
    if (req.ifi_change & IFF_UP) {
        bool up=(req.ifi_flags & IFF_UP)!=0;
        if (net_interface_is_up(ns, index)!=up) {
            rc=net_interface_set_up(ns, index,up); if (rc) return rc;
        }
    }
    netlink_network_changed(ns);
    return 0;
}

/** @brief Apply an authorized primary IPv4 address request within one network.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param h Validated request header and bounded attributes.
 * @param req Copied address record selecting the interface.
 * @param remove True to delete the matching address.
 * @return Zero or negative errno. Validation failure preserves configuration.
 */
static int nl_change_address4(struct net *ns, const struct nlmsghdr *h, const struct ifaddrmsg *req, bool remove)
{
    if (!req->ifa_index || req->ifa_prefixlen>32) return -LINUX_EINVAL;
    struct net_interface *iface=net_interface_get(ns, req->ifa_index);
    if (!iface) return req->ifa_index==NET_IF_LOOPBACK ? -LINUX_EOPNOTSUPP : -LINUX_ENODEV;
    const struct rtattr *a[10]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(*req),
                          h->nlmsg_len-sizeof(*h)-sizeof(*req),a,10);
    if (rc) return rc;
    for (unsigned i=0;i<10;++i)
        if (a[i] && i!=IFA_LOCAL && i!=IFA_ADDRESS && i!=IFA_FLAGS &&
            i!=IFA_BROADCAST && i!=IFA_LABEL && i!=IFA_CACHEINFO &&
            i!=IFA_RT_PRIORITY) return -LINUX_EOPNOTSUPP;
    if (!a[IFA_LOCAL] && !a[IFA_ADDRESS]) return -LINUX_EINVAL;
    uint32_t ip=0, peer=0, broadcast=0, flags=req->ifa_flags;
    rc=nl_copy_attr(a[IFA_LOCAL] ? a[IFA_LOCAL] : a[IFA_ADDRESS],&ip,4); if (rc) return rc;
    if (a[IFA_LOCAL] && a[IFA_ADDRESS]) {
        rc=nl_copy_attr(a[IFA_ADDRESS],&peer,4); if (rc) return rc;
        if (peer!=ip) return -LINUX_EOPNOTSUPP;
    }
    if (a[IFA_FLAGS]) { rc=nl_copy_attr(a[IFA_FLAGS],&flags,4); if (rc) return rc; }
    if (flags & ~(IFA_F_PERMANENT | IFA_F_NOPREFIXROUTE | IFA_F_DEPRECATED)) return -LINUX_EOPNOTSUPP;
    struct net_ipv4_address_state policy = {.flags = flags, .scope = req->ifa_scope,
        .preferred_until = UINT64_MAX, .valid_until = UINT64_MAX};
    if (a[IFA_RT_PRIORITY]) {
        rc = nl_copy_attr(a[IFA_RT_PRIORITY], &policy.metric, 4);
        if (rc) return rc;
    }
    if (a[IFA_LABEL]) {
        char name[NET_IF_NAME_LEN];
        if (!net_interface_name(ns, req->ifa_index,name)) return -LINUX_ENODEV;
        uint32_t n=a[IFA_LABEL]->rta_len-sizeof(struct rtattr);
        if (n!=__builtin_strlen(name)+1 || __builtin_memcmp(a[IFA_LABEL]+1,name,n))
            return -LINUX_EOPNOTSUPP;
    }
    if (a[IFA_CACHEINFO]) {
        struct ifa_cacheinfo cache;
        rc=nl_copy_attr(a[IFA_CACHEINFO],&cache,sizeof(cache)); if (rc) return rc;
        if (!cache.ifa_valid || cache.ifa_prefered > cache.ifa_valid) return -LINUX_EINVAL;
        policy.preferred_until = nl_deadline(cache.ifa_prefered);
        policy.valid_until = nl_deadline(cache.ifa_valid);
        if (!cache.ifa_prefered) policy.flags |= IFA_F_DEPRECATED;
    }
    if (policy.valid_until == UINT64_MAX) policy.flags |= IFA_F_PERMANENT;
    else policy.flags &= ~IFA_F_PERMANENT;
    ip=__builtin_bswap32(ip);
    if (!ip || ip>=0xe0000000u) return -LINUX_EINVAL;
    uint32_t mask=req->ifa_prefixlen ? UINT32_MAX << (32u-req->ifa_prefixlen) : 0;
    if (a[IFA_BROADCAST]) { rc=nl_copy_attr(a[IFA_BROADCAST],&broadcast,4); if (rc) return rc;
        broadcast=__builtin_bswap32(broadcast); }
    else broadcast=ip | ~mask;
    bool found=iface->config.local_ip==ip && iface->config.subnet_mask==mask;
    if (remove) {
        if (!found) return -LINUX_EADDRNOTAVAIL;
        return net_interface_configure_ipv4(ns, req->ifa_index,0,0,0);
    }
    if (iface->config.local_ip &&
        ((h->nlmsg_flags & NLM_F_EXCL) || !(h->nlmsg_flags & NLM_F_REPLACE)))
        return -LINUX_EEXIST;
    return net_interface_set_ipv4(ns, req->ifa_index,ip,mask,broadcast,&policy);
}

/** @brief Dispatch an authorized IPv4 or IPv6 address request to its network.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param h Checked request. @param remove True for delete. @return Zero or errno. */
static int nl_change_address(struct net *ns, const struct nlmsghdr *h, bool remove)
{
    if (h->nlmsg_len < sizeof(*h)+sizeof(struct ifaddrmsg)) return -LINUX_EINVAL;
    struct ifaddrmsg req; __builtin_memcpy(&req,h+1,sizeof(req));
    if (req.ifa_family == AF_INET) return nl_change_address4(ns, h,&req,remove);
    if (req.ifa_family != AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (!req.ifa_index || req.ifa_prefixlen > 128) return -LINUX_EINVAL;
    const struct rtattr *a[10]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(req),
                          h->nlmsg_len-sizeof(*h)-sizeof(req),a,10); if (rc) return rc;
    for (unsigned i=0;i<10;++i)
        if (a[i] && i!=IFA_LOCAL && i!=IFA_ADDRESS && i!=IFA_FLAGS && i!=IFA_CACHEINFO &&
            i!=IFA_LABEL && i!=IFA_RT_PRIORITY)
            return -LINUX_EOPNOTSUPP;
    if (!a[IFA_LOCAL] && !a[IFA_ADDRESS]) return -LINUX_EINVAL;
    struct net_ipv6_address entry={.ifindex=req.ifa_index,.prefix_length=req.ifa_prefixlen,
        .scope=req.ifa_scope,.flags=req.ifa_flags,.preferred_until=UINT64_MAX,.valid_until=UINT64_MAX};
    rc=nl_copy_attr(a[IFA_LOCAL] ? a[IFA_LOCAL] : a[IFA_ADDRESS],&entry.address,16); if (rc) return rc;
    if (a[IFA_LOCAL] && a[IFA_ADDRESS]) {
        struct in6_addr peer; rc=nl_copy_attr(a[IFA_ADDRESS],&peer,16); if (rc) return rc;
        static const struct in6_addr zero;
        if (__builtin_memcmp(&entry.address,&peer,16) && __builtin_memcmp(&peer,&zero,16))
            return -LINUX_EOPNOTSUPP;
    }
    if (a[IFA_FLAGS]) { rc=nl_copy_attr(a[IFA_FLAGS],&entry.flags,4); if (rc) return rc; }
    if (entry.flags & ~(NET_IPV6_ADDR_NODAD|NET_IPV6_ADDR_PERMANENT|NET_IPV6_ADDR_DEPRECATED|
                        NET_IPV6_ADDR_NOPREFIXROUTE|NET_IPV6_ADDR_MANAGETEMPADDR)) return -LINUX_EOPNOTSUPP;
    if ((entry.flags & NET_IPV6_ADDR_MANAGETEMPADDR) && entry.prefix_length!=64) return -LINUX_EINVAL;
    if ((rc=nl_copy_attr(a[IFA_RT_PRIORITY],&entry.route_metric,4))) return rc;
    if (a[IFA_LABEL]) {
        const char *label=(const char *)(a[IFA_LABEL]+1);
        uint32_t n=a[IFA_LABEL]->rta_len-sizeof(struct rtattr);
        char expected[NET_IF_NAME_LEN];
        if (!net_interface_name(ns, entry.ifindex,expected)) return -LINUX_ENODEV;
        uint32_t expected_n=__builtin_strlen(expected)+1;
        if (n!=expected_n || __builtin_memcmp(label,expected,n)) return -LINUX_EOPNOTSUPP;
    }
    if (a[IFA_CACHEINFO]) {
        struct ifa_cacheinfo cache;
        rc=nl_copy_attr(a[IFA_CACHEINFO],&cache,sizeof(cache)); if (rc) return rc;
        if (!cache.ifa_valid || cache.ifa_prefered > cache.ifa_valid) return -LINUX_EINVAL;
        entry.preferred_until=nl_deadline(cache.ifa_prefered);
        entry.valid_until=nl_deadline(cache.ifa_valid);
    }
    if (entry.preferred_until<=time_uptime_ms()) entry.flags|=NET_IPV6_ADDR_DEPRECATED;
    if (entry.valid_until==UINT64_MAX) entry.flags|=NET_IPV6_ADDR_PERMANENT;
    else entry.flags &= ~NET_IPV6_ADDR_PERMANENT;
    struct net_ipv6_address *existing; uint32_t count;
    rc=nl_addresses(ns, &existing,&count); if (rc) return rc;
    bool found=false;
    for (uint32_t i=0;i<count;++i)
        if (existing[i].ifindex==entry.ifindex && !__builtin_memcmp(&existing[i].address,&entry.address,16))
            { found=true; break; }
    kernel_free(existing);
    if (!remove && found &&
        ((h->nlmsg_flags & NLM_F_EXCL) || !(h->nlmsg_flags & NLM_F_REPLACE)))
        return -LINUX_EEXIST;
    if (remove && !found) return -LINUX_EADDRNOTAVAIL;
    return net_ipv6_address_update(ns, &entry,remove);
}

/** @brief Apply an authorized IPv4 route request to its network's route table.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param h Validated request header and bounded attributes.
 * @param req Copied route record.
 * @param remove True to delete the matching route.
 * @return Zero or negative errno. Success notifies this network's subscribers.
 */
static int nl_change_route4(struct net *ns, const struct nlmsghdr *h, const struct rtmsg *req, bool remove)
{
    if (req->rtm_dst_len>32 || req->rtm_src_len || req->rtm_tos || (req->rtm_flags & ~RTNH_F_ONLINK) ||
        (req->rtm_table && req->rtm_table!=RT_TABLE_MAIN) ||
        (req->rtm_type && req->rtm_type!=RTN_UNICAST)) return -LINUX_EOPNOTSUPP;
    const struct rtattr *a[31]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(*req),
                          h->nlmsg_len-sizeof(*h)-sizeof(*req),a,31);
    if (rc) return rc;
    for (unsigned i=0;i<31;++i)
        if (a[i] && i!=RTA_DST && i!=RTA_GATEWAY && i!=RTA_OIF &&
            i!=RTA_PRIORITY && i!=RTA_TABLE && i!=RTA_PREFSRC && i!=RTA_PREF && i!=RTA_NH_ID) return -LINUX_EOPNOTSUPP;
    if (req->rtm_dst_len && !a[RTA_DST]) return -LINUX_EINVAL;
    struct net_ipv4_route route={.mask=req->rtm_dst_len ? UINT32_MAX << (32u-req->rtm_dst_len) : 0,
                                  .flags=RTF_UP,.protocol=req->rtm_protocol,.scope=req->rtm_scope,
                                  .onlink=(req->rtm_flags & RTNH_F_ONLINK)!=0};
    if ((rc=nl_copy_attr(a[RTA_DST],&route.destination,4)) ||
        (rc=nl_copy_attr(a[RTA_GATEWAY],&route.gateway,4)) ||
        (rc=nl_copy_attr(a[RTA_OIF],&route.ifindex,4)) ||
        (rc=nl_copy_attr(a[RTA_PRIORITY],&route.metric,4)) ||
        (rc=nl_copy_attr(a[RTA_PREFSRC],&route.preferred_source,4)) ||
        (rc=nl_copy_attr(a[RTA_NH_ID],&route.nexthop_id,4))) return rc;
    route.destination=__builtin_bswap32(route.destination) & route.mask;
    route.gateway=__builtin_bswap32(route.gateway);
    route.preferred_source=__builtin_bswap32(route.preferred_source);
    uint8_t preference=0;
    if ((rc=nl_copy_attr(a[RTA_PREF],&preference,1))) return rc;
    if (preference) return -LINUX_EOPNOTSUPP;
    if (a[RTA_NH_ID]) {
        if (!route.nexthop_id || a[RTA_GATEWAY] || a[RTA_OIF]) return -LINUX_EINVAL;
        const struct net_nexthop *next=net_nexthop_get(ns,route.nexthop_id);
        if (!next) return -LINUX_ENOENT;
        if (next->family!=AF_INET) return -LINUX_EINVAL;
        route.ifindex=next->ifindex;
        route.gateway=next->gateway.ipv4;
        route.onlink=(next->flags & RTNH_F_ONLINK)!=0;
        if (route.gateway) route.flags|=RTF_GATEWAY;
    }
    if (a[RTA_TABLE]) { uint32_t table; rc=nl_copy_attr(a[RTA_TABLE],&table,4); if (rc) return rc;
        if (table!=RT_TABLE_MAIN) return -LINUX_EOPNOTSUPP; }
    if (a[RTA_GATEWAY]) { if (!route.gateway) return -LINUX_EINVAL; route.flags|=RTF_GATEWAY; }
    if (route.mask==UINT32_MAX) route.flags|=RTF_HOST;
    if (!route.ifindex) {
        struct net_ipv4_path path;
        rc=net_ipv4_route_lookup(ns, route.gateway ? route.gateway : route.destination,0,0,&path);
        if (rc) return rc;
        route.ifindex=path.ifindex;
    }
    if (remove && !route.mask && !route.gateway && !route.nexthop_id) {
        struct net_interface *iface=net_interface_get(ns, route.ifindex);
        if (!iface || !iface->config.gateway_ip) return -LINUX_ESRCH;
        route.gateway=iface->config.gateway_ip; route.flags|=RTF_GATEWAY;
    }
    bool replace=(h->nlmsg_flags & NLM_F_REPLACE)!=0;
    if (!remove && replace && !(h->nlmsg_flags & NLM_F_CREATE)) {
        uint32_t count=net_ipv4_routes(ns, NULL,0);
        if (count>NL_MESSAGE_MAX/sizeof(struct net_ipv4_route)) return -LINUX_ENOBUFS;
        struct net_ipv4_route *entries=count ? kernel_malloc((size_t)count*sizeof(*entries)) : NULL;
        if (count && !entries) return -LINUX_ENOMEM;
        if (net_ipv4_routes(ns, entries,count)>count) { kernel_free(entries); return -LINUX_EAGAIN; }
        bool found=false;
        for (uint32_t i=0;i<count;++i)
            if (entries[i].destination==route.destination && entries[i].mask==route.mask &&
                entries[i].ifindex==route.ifindex && entries[i].gateway==route.gateway &&
                entries[i].nexthop_id==route.nexthop_id) { found=true; break; }
        kernel_free(entries); if (!found) return -LINUX_ESRCH;
    }
    rc=net_ipv4_route_update(ns, &route,remove,replace);
    if (!rc) netlink_network_changed(ns);
    return rc;
}

/** @brief Dispatch an authorized IPv4 or IPv6 route request to its network.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param h Checked request. @param remove True for delete. @return Zero or errno. */
static int nl_change_route(struct net *ns, const struct nlmsghdr *h, bool remove)
{
    if (h->nlmsg_len < sizeof(*h)+sizeof(struct rtmsg)) return -LINUX_EINVAL;
    struct rtmsg req; __builtin_memcpy(&req,h+1,sizeof(req));
    if (req.rtm_family == AF_INET) return nl_change_route4(ns, h,&req,remove);
    if (req.rtm_family != AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (req.rtm_dst_len > 128 || req.rtm_src_len || req.rtm_tos || (req.rtm_flags & ~RTNH_F_ONLINK) ||
        (req.rtm_table && req.rtm_table!=RT_TABLE_MAIN) ||
        (req.rtm_type && req.rtm_type!=RTN_UNICAST)) return -LINUX_EOPNOTSUPP;
    const struct rtattr *a[31]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(req),
                          h->nlmsg_len-sizeof(*h)-sizeof(req),a,31); if (rc) return rc;
    for (unsigned i=0;i<31;++i)
        if (a[i] && i!=RTA_DST && i!=RTA_GATEWAY && i!=RTA_OIF && i!=RTA_PRIORITY && i!=RTA_TABLE && i!=RTA_PREFSRC && i!=RTA_PREF &&
            i!=RTA_NH_ID && i!=RTA_EXPIRES)
            return -LINUX_EOPNOTSUPP;
    struct net_ipv6_route route={.prefix_length=req.rtm_dst_len,.metric=1024,.flags=RTF_UP,
        .protocol=req.rtm_protocol,.onlink=(req.rtm_flags & RTNH_F_ONLINK)!=0,.valid_until=UINT64_MAX};
    if (req.rtm_dst_len && !a[RTA_DST]) return -LINUX_EINVAL;
    if ((rc=nl_copy_attr(a[RTA_DST],&route.destination,16)) ||
        (rc=nl_copy_attr(a[RTA_GATEWAY],&route.gateway,16)) ||
        (rc=nl_copy_attr(a[RTA_OIF],&route.ifindex,4)) ||
        (rc=nl_copy_attr(a[RTA_PRIORITY],&route.metric,4)) ||
        (rc=nl_copy_attr(a[RTA_PREFSRC],&route.preferred_source,16)) ||
        (rc=nl_copy_attr(a[RTA_PREF],&route.preference,1)) ||
        (rc=nl_copy_attr(a[RTA_NH_ID],&route.nexthop_id,4))) return rc;
    if (route.preference==2 || route.preference>3) return -LINUX_EINVAL;
    if (a[RTA_EXPIRES]) {
        uint32_t seconds=0;
        rc=nl_copy_attr(a[RTA_EXPIRES],&seconds,4); if (rc) return rc;
        route.valid_until=nl_deadline(seconds);
    }
    if (a[RTA_NH_ID]) {
        if (!route.nexthop_id || a[RTA_GATEWAY] || a[RTA_OIF]) return -LINUX_EINVAL;
        const struct net_nexthop *next=net_nexthop_get(ns,route.nexthop_id);
        if (!next) return -LINUX_ENOENT;
        if (next->family!=AF_INET6) return -LINUX_EINVAL;
        route.ifindex=next->ifindex;
        route.gateway=next->gateway.ipv6;
        route.onlink=(next->flags & RTNH_F_ONLINK)!=0;
        static const struct in6_addr zero;
        if (__builtin_memcmp(&route.gateway,&zero,16)) route.flags|=RTF_GATEWAY;
    }
    if (!route.ifindex) return -LINUX_EINVAL;
    if (a[RTA_TABLE]) { uint32_t table; rc=nl_copy_attr(a[RTA_TABLE],&table,4); if (rc) return rc;
        if (table!=RT_TABLE_MAIN) return -LINUX_EOPNOTSUPP; }
    if (a[RTA_GATEWAY]) route.flags|=RTF_GATEWAY;
    if (route.prefix_length==128) route.flags|=RTF_HOST;
    /* Canonicalize host bits exactly as the protocol route table does. */
    for (uint32_t bit=route.prefix_length;bit<128;++bit)
        route.destination.s6_addr[bit/8] &= (uint8_t)~(0x80u >> (bit%8));
    struct net_ipv6_route *existing; uint32_t count;
    rc=nl_routes(ns, &existing,&count); if (rc) return rc;
    bool found=false;
    for (uint32_t i=0;i<count;++i)
        if (existing[i].ifindex==route.ifindex && existing[i].prefix_length==route.prefix_length &&
            !__builtin_memcmp(&existing[i].destination,&route.destination,16) &&
            !__builtin_memcmp(&existing[i].gateway,&route.gateway,16) &&
            existing[i].nexthop_id==route.nexthop_id && existing[i].metric==route.metric) { found=true; break; }
    kernel_free(existing);
    if (!remove && found &&
        ((h->nlmsg_flags & NLM_F_EXCL) || !(h->nlmsg_flags & NLM_F_REPLACE)))
        return -LINUX_EEXIST;
    if (!remove && !found && (h->nlmsg_flags & NLM_F_REPLACE) && !(h->nlmsg_flags & NLM_F_CREATE))
        return -LINUX_ESRCH;
    if (remove && !found) return -LINUX_ESRCH;
    return net_ipv6_route_update(ns, &route,remove);
}

/** @brief Process one checked request and append its response or error.
 * @param b Output builder. @param h Complete native request. @return Zero or staging error.
 * Routing changes require CAP_NET_ADMIN in the creating network's user owner.
 */
static int nl_request(struct nl_builder *b, const struct nlmsghdr *h)
{
    uint32_t original=b->used;
    struct net *ns = b->net_ns;
    int rc;
    if (!(h->nlmsg_flags & NLM_F_REQUEST)) rc=-LINUX_EINVAL;
    else if (h->nlmsg_type==RTM_GETLINK || h->nlmsg_type==RTM_GETADDR || h->nlmsg_type==RTM_GETROUTE ||
             h->nlmsg_type==RTM_GETNEIGH || h->nlmsg_type==RTM_GETNEXTHOP)
        rc=nl_dump(b,h);
    else if (h->nlmsg_type==RTM_NEWLINK || h->nlmsg_type==RTM_SETLINK || h->nlmsg_type==RTM_DELLINK ||
             h->nlmsg_type==RTM_NEWADDR || h->nlmsg_type==RTM_DELADDR ||
             h->nlmsg_type==RTM_NEWROUTE || h->nlmsg_type==RTM_DELROUTE ||
             h->nlmsg_type==RTM_NEWNEXTHOP || h->nlmsg_type==RTM_DELNEXTHOP) {
        struct task_struct *task=sched_current_task();
        if (!task_ns_capable(task, ns ? ns->user_ns : NULL, CAP_NET_ADMIN)) rc=-LINUX_EPERM;
        else if ((h->nlmsg_flags & NLM_F_ECHO) ||
                 ((h->nlmsg_flags & NLM_F_APPEND) && h->nlmsg_type!=RTM_NEWROUTE))
            rc=-LINUX_EOPNOTSUPP;
        else if (h->nlmsg_type==RTM_NEWLINK || h->nlmsg_type==RTM_SETLINK || h->nlmsg_type==RTM_DELLINK)
            rc=nl_change_link(ns, h);
        else if (h->nlmsg_type==RTM_NEWADDR || h->nlmsg_type==RTM_DELADDR)
            rc=nl_change_address(ns, h,h->nlmsg_type==RTM_DELADDR);
        else if (h->nlmsg_type==RTM_NEWNEXTHOP || h->nlmsg_type==RTM_DELNEXTHOP)
            rc=nl_change_nexthop(ns, h,h->nlmsg_type==RTM_DELNEXTHOP);
        else rc=nl_change_route(ns, h,h->nlmsg_type==RTM_DELROUTE);
    } else rc=-LINUX_EOPNOTSUPP;
    if (rc) { b->used=original; return nl_error(b,h,rc); }
    bool dump=(h->nlmsg_type==RTM_GETLINK || h->nlmsg_type==RTM_GETADDR || h->nlmsg_type==RTM_GETROUTE ||
               h->nlmsg_type==RTM_GETNEIGH || h->nlmsg_type==RTM_GETNEXTHOP) &&
              (h->nlmsg_flags & NLM_F_DUMP)==NLM_F_DUMP;
    if ((h->nlmsg_flags & NLM_F_ACK) && !dump) return nl_error(b,h,0);
    return 0;
}

/** @brief Describe the registered control family and its supported operations.
 * @param b Reply staging builder. @param h Checked GETFAMILY request.
 * @param dump Select multipart flags. @return Zero or staging error.
 * The static notify group uses Linux's reserved controller group ID.
 */
static int nl_ctrl_family(struct nl_builder *b, const struct nlmsghdr *h, bool dump)
{
    uint32_t start = b->used;
    struct genlmsghdr *reply = nl_begin(b, GENL_ID_CTRL, dump ? NLM_F_MULTI : 0,
                                       h->nlmsg_seq, sizeof(*reply));
    if (!reply) return -LINUX_ENOBUFS;
    *reply = (struct genlmsghdr){.cmd = CTRL_CMD_NEWFAMILY, .version = 2};
    const uint16_t id = GENL_ID_CTRL;
    const uint32_t version = 2, zero = 0;
    const struct {
        struct nlattr entry, id;
        uint32_t command;
        struct nlattr flags;
        uint32_t capabilities;
    } operations = {
        .entry = {20, 1}, .id = {8, CTRL_ATTR_OP_ID}, .command = CTRL_CMD_GETFAMILY,
        .flags = {8, CTRL_ATTR_OP_FLAGS}, .capabilities = GENL_CMD_CAP_DO | GENL_CMD_CAP_DUMP
    };
    const struct {
        struct nlattr entry, id;
        uint32_t group;
        struct nlattr name;
        char value[8];
    } groups = {
        .entry = {24, 1}, .id = {8, CTRL_ATTR_MCAST_GRP_ID}, .group = NL_CTRL_NOTIFY_GROUP,
        .name = {11, CTRL_ATTR_MCAST_GRP_NAME}, .value = "notify"
    };
    int rc = nl_attr(b, start, CTRL_ATTR_FAMILY_NAME, "nlctrl", sizeof("nlctrl"));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_FAMILY_ID, &id, sizeof(id));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_VERSION, &version, sizeof(version));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_HDRSIZE, &zero, sizeof(zero));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_MAXATTR, &zero, sizeof(zero));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_OPS, &operations, sizeof(operations));
    if (!rc) rc = nl_attr(b, start, CTRL_ATTR_MCAST_GROUPS, &groups, sizeof(groups));
    return rc;
}

/** @brief Resolve a registered generic family using Linux controller attributes.
 * @param b Reply builder. @param h Checked request. @return Zero or native errno.
 * Unknown families return ENOENT without advertising unavailable protocols.
 * Name lookup takes precedence when both name and ID attributes are supplied.
 */
static int nl_ctrl_getfamily(struct nl_builder *b, const struct nlmsghdr *h)
{
    bool dump = (h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
    uint16_t id = 0;
    const char *name = NULL;
    bool has_id = false;
    uint32_t offset = NLMSG_HDRLEN + GENL_HDRLEN;
    while (h->nlmsg_len - offset >= NLA_HDRLEN) {
        struct nlattr attr;
        __builtin_memcpy(&attr, (const uint8_t *)h + offset, sizeof(attr));
        if (attr.nla_len < NLA_HDRLEN || attr.nla_len > h->nlmsg_len - offset) break;
        uint32_t length = attr.nla_len - NLA_HDRLEN;
        const void *value = (const uint8_t *)h + offset + NLA_HDRLEN;
        switch (attr.nla_type & NLA_TYPE_MASK) {
        case CTRL_ATTR_FAMILY_ID:
            if (length < sizeof(id)) return -LINUX_ERANGE;
            __builtin_memcpy(&id, value, sizeof(id));
            has_id = true;
            break;
        case CTRL_ATTR_FAMILY_NAME:
            if (!length) return -LINUX_EINVAL;
            uint32_t name_length = 0;
            uint32_t limit = length < GENL_NAMSIZ ? length : GENL_NAMSIZ;
            while (name_length < limit && ((const char *)value)[name_length]) ++name_length;
            if (name_length == limit) return -LINUX_EINVAL;
            if (length > GENL_NAMSIZ) return -LINUX_ERANGE;
            name = value;
            break;
        default:
            break;
        }
        uint32_t advance = NLA_ALIGN(attr.nla_len);
        if (advance > h->nlmsg_len - offset) break;
        offset += advance;
    }
    if (!dump) {
        if (!name && !has_id) return -LINUX_EINVAL;
#ifdef CONFIG_CFG80211
        if (name ? !__builtin_strcmp(name, "nl80211") : id == NL80211_FAMILY)
            return nl80211_family(b, h, false);
#endif
        if (name ? __builtin_strcmp(name, "nlctrl") != 0 : id != GENL_ID_CTRL)
            return -LINUX_ENOENT;
    }
    int rc = nl_ctrl_family(b, h, dump);
#ifdef CONFIG_CFG80211
    if (!rc && dump) rc = nl80211_family(b, h, true);
#endif
    if (!rc && dump) rc = nl_done(b, h->nlmsg_seq);
    return rc;
}

/** @brief Dispatch generic control requests through the ordinary reply queue.
 * @param b Reply builder. @param h Checked netlink frame.
 * @return Zero or staging error. Semantic failures are queued NLMSG_ERROR replies.
 * Successful data and ACK use separate datagrams so a libnl data callback may
 * stop parsing before its next nl_wait_for_ack call.
 */
static int nl_generic_request(struct nl_builder *b, const struct nlmsghdr *h)
{
    if (!(h->nlmsg_flags & NLM_F_REQUEST) || h->nlmsg_type < NLMSG_MIN_TYPE)
        return (h->nlmsg_flags & NLM_F_ACK) ? nl_error(b, h, 0) : 0;
    struct nl_builder original = *b;
    uint32_t completion_length = b->completion ? b->completion->length : 0;
    int rc;
    bool known_family = h->nlmsg_type == GENL_ID_CTRL;
#ifdef CONFIG_CFG80211
    known_family |= h->nlmsg_type == NL80211_FAMILY;
#endif
    if (!known_family) rc = -LINUX_ENOENT;
    else if (h->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN) rc = -LINUX_EINVAL;
#ifdef CONFIG_CFG80211
    else if (h->nlmsg_type == NL80211_FAMILY) rc = nl80211_request(b, h);
#endif
    else {
        const struct genlmsghdr *request = (const void *)(h + 1);
        rc = request->cmd == CTRL_CMD_GETFAMILY ? nl_ctrl_getfamily(b, h) : -LINUX_EOPNOTSUPP;
    }
#ifdef CONFIG_CFG80211
    if (rc == NL_REQUEST_DEFERRED) return 0;
#endif
    if (rc) {
        nl_messages_free(original.message->next);
        original.message->next = NULL;
        if (b->socket) b->socket->queued_bytes -= b->reserved - original.reserved;
        *b = original;
        if (b->completion) b->completion->length = completion_length;
        return nl_error(b, h, rc);
    }
    if ((h->nlmsg_flags & NLM_F_ACK) && (h->nlmsg_flags & NLM_F_DUMP) != NLM_F_DUMP) {
        if (b->message != original.message || b->used > original.used) {
            if (!b->completion) return -LINUX_ENOBUFS;
            struct nl_builder ack = {
                .message = b->completion, .used = b->completion->length, .port = b->port,
                .socket = b->socket, .extack = b->extack,
            };
            rc = nl_error(&ack, h, 0);
            b->completion->length = ack.used;
            return rc;
        }
        return nl_error(b, h, 0);
    }
    return 0;
}

/** @brief Deliver a udev datagram within its socket's retained creating scope.
 * @param sender Sending socket under execution ownership. @param data Validated bytes.
 * @param length Nonzero bounded payload size. @param address Explicit user destination.
 * @param address_length User address size. @return Bytes accepted or negative errno.
 * @note The caller needs CAP_NET_ADMIN. Kernel-originated group 1 is not writable.
 * Userspace delivery requires initial user namespace CAP_NET_ADMIN.
 */
static int nl_uevent_send(struct netlink_socket *sender, const void *data, uint32_t length,
                          uint64_t address, uint32_t address_length)
{
    struct task_struct *task = sched_current_task();
    if (!task || !(task_initial_capabilities(task) & (1ULL << CAP_NET_ADMIN)) || !address)
        return -LINUX_EPERM;
    struct sockaddr_nl dst;
    if ((int32_t)address_length < (int32_t)sizeof(dst))
        return -LINUX_EINVAL;
    int rc = socket_user_import(task, address, &dst, sizeof(dst));
    if (rc)
        return rc;
    if (dst.nl_family != AF_NETLINK)
        return -LINUX_EAFNOSUPPORT;
    if ((dst.nl_groups & NL_UEVENT_KERNEL_GROUP) || (!dst.nl_groups && !dst.nl_pid))
        return -LINUX_EPERM;
    if (dst.nl_groups && (dst.nl_groups != NL_UEVENT_UDEV_GROUP || dst.nl_pid))
        return -LINUX_EOPNOTSUPP;

    rc = nl_autobind(sender, task);
    if (rc)
        return rc;
    const struct ucred credentials = {(int32_t)sched_task_tgid(task), task->uid, task->gid};
    void *payload = kernel_malloc(length);
    if (!payload)
        return -LINUX_ENOBUFS;
    __builtin_memcpy(payload, data, length);
    if (dst.nl_groups) {
        nl_multicast(sender->net_ns, NETLINK_KOBJECT_UEVENT, dst.nl_groups, payload, length, sender, &credentials, false);
        rc = (int)length;
    } else {
        rc = -LINUX_ECONNREFUSED;
        for (struct netlink_socket *s = netlink_sockets; s; s = s->next) {
            if (s->net_ns != sender->net_ns || s->protocol != sender->protocol ||
                !s->bound || s->port != dst.nl_pid)
                continue;
            rc = nl_queue_datagram(s, sender->port, 0, payload, length, &credentials);
            if (rc > 0)
                kernel_poll_readiness_notify();
            if (rc >= 0)
                rc = (int)length;
            break;
        }
    }
    kernel_free(payload);
    return rc;
}

/** @brief Erase copied control attributes before releasing their allocation.
 * @param bytes Owned netlink request. @param length Complete allocated bytes.
 * Wireless requests may contain secret keys in either modern or legacy fields.
 */
static void nl_request_free(uint8_t *bytes, uint32_t length)
{
    memzero_explicit(bytes, length);
    kernel_free(bytes);
}

/** @brief Process a route request or deliver a privileged userspace uevent.
 * @param file Pinned OFD. @param data Validated bytes. @param length Input length.
 * @param flags Linux send flags. @param address Optional user destination.
 * @param address_length Address length. @return Bytes accepted or errno.
 * Per-socket send limits retain the bounded datagram maximum. Reply queue
 * capacity is reserved before any request mutation or reply publication.
 * Route processing consumes the valid message prefix, ignoring malformed or
 * incomplete trailing bytes. The accepted byte count includes that tail.
 */
int task_netlink_send(struct task_file *file,const void *data,uint32_t length,uint32_t flags,
                      uint64_t address,uint32_t address_length)
{
    struct netlink_socket *s=nl_socket(file);
    if (!s) return -LINUX_EBADF;
    if (flags & ~(MSG_DONTWAIT|MSG_NOSIGNAL)) return -LINUX_EOPNOTSUPP;
    if (length > NL_MESSAGE_MAX || length > s->sndbuf - 32u) return -LINUX_EMSGSIZE;
    if (s->protocol == NETLINK_KOBJECT_UEVENT) {
        if (!length) return -LINUX_ENODATA;
        return nl_uevent_send(s, data, length, address, address_length);
    }
    if (!length) return -LINUX_EMSGSIZE;
    if (address) {
        if (address_length < sizeof(struct sockaddr_nl)) return -LINUX_EINVAL;
        struct sockaddr_nl dst;
        int rc=socket_user_import(sched_current_task(),address,&dst,sizeof(dst)); if (rc) return rc;
        if (dst.nl_family!=AF_NETLINK) return -LINUX_EAFNOSUPPORT;
        if (dst.nl_pid || dst.nl_groups) return -LINUX_ECONNREFUSED;
    }
    const uint8_t *input=data;
    uint32_t pos=0, maximum_reply=0, requests=0;
    bool has_dump=false, multipart=false, separate_ack=false;
    while (length-pos >= sizeof(struct nlmsghdr)) {
        struct nlmsghdr h; __builtin_memcpy(&h,input+pos,sizeof(h));
        if (h.nlmsg_len < sizeof(h) || h.nlmsg_len > length-pos) break;
        uint32_t advance=NLMSG_ALIGN(h.nlmsg_len);
        if (advance > length-pos) advance=length-pos;
        uint32_t error_size=NLMSG_ALIGN(sizeof(struct nlmsghdr)+sizeof(struct nlmsgerr)+
                                         h.nlmsg_len-sizeof(struct nlmsghdr));
        if (error_size > NL_MESSAGE_MAX-maximum_reply) return -LINUX_ENOBUFS;
        maximum_reply+=error_size; ++requests;
        separate_ack |= s->protocol == NETLINK_GENERIC && (h.nlmsg_flags & NLM_F_ACK) &&
                        (h.nlmsg_flags & NLM_F_DUMP) != NLM_F_DUMP;
        bool generic_dump = h.nlmsg_type == GENL_ID_CTRL && (h.nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
#ifdef CONFIG_CFG80211
        generic_dump |= nl80211_is_dump(&h);
#endif
        bool dump_request = s->protocol == NETLINK_GENERIC ? generic_dump :
            (h.nlmsg_type==RTM_GETLINK || h.nlmsg_type==RTM_GETADDR ||
             h.nlmsg_type==RTM_GETROUTE || h.nlmsg_type==RTM_GETNEIGH ||
             h.nlmsg_type==RTM_GETNEXTHOP);
        if (dump_request) {
            has_dump=true;
            multipart |= (h.nlmsg_flags & NLM_F_DUMP)==NLM_F_DUMP;
        }
        pos+=advance;
    }
    uint32_t valid_length=pos;
    if (!requests) {
        int rc=nl_autobind(s,sched_current_task());
        return rc ? rc : (int)length;
    }
    if (has_dump && requests>1) return -LINUX_EOPNOTSUPP;
    uint32_t reserved=NL_MESSAGE_MAX*((multipart || separate_ack) ? 2u : 1u);
    if (!nl_queue_room(s, reserved)) return -LINUX_ENOBUFS;
    uint8_t *bytes=kernel_malloc(length);
    if (!bytes) return -LINUX_ENOMEM;
    __builtin_memcpy(bytes,input,length);
    struct netlink_message *message=kernel_malloc(sizeof(*message)+NL_MESSAGE_MAX);
    if (!message) { nl_request_free(bytes, length); return -LINUX_ENOMEM; }
    *message=(struct netlink_message){0};
    struct netlink_message *completion=NULL;
    if (multipart || separate_ack) {
        uint32_t completion_size = separate_ack ? NL_MESSAGE_MAX : sizeof(struct nlmsghdr)+sizeof(int32_t);
        completion=kernel_malloc(sizeof(*completion)+completion_size);
        if (!completion) { kernel_free(message); nl_request_free(bytes, length); return -LINUX_ENOMEM; }
        *completion=(struct netlink_message){0};
    }
    int rc=nl_autobind(s,sched_current_task());
    if (rc) { kernel_free(completion); kernel_free(message); nl_request_free(bytes, length); return rc; }
    /* Reserve initial data and completion before dispatch. Further multipart
     * data datagrams reserve their own slots before allocating and publishing. */
    s->queued_bytes+=reserved;
    struct nl_builder builder={.message=message,.completion=completion,.socket=s,
        .net_ns=s->net_ns,.port=s->port,.reserved=reserved};
    for (pos=0;pos<valid_length;) {
        const struct nlmsghdr *h=(const void *)(bytes+pos);
        struct netlink_ext_ack extack = {0};
        builder.extack = s->ext_ack ? &extack : NULL;
        rc = s->protocol == NETLINK_GENERIC ? nl_generic_request(&builder, h) : nl_request(&builder, h);
        if (rc) {
            s->queued_bytes-=builder.reserved;
            kernel_free(completion); nl_messages_free(message); nl_request_free(bytes, length); return rc;
        }
        pos+=NLMSG_ALIGN(h->nlmsg_len);
    }
    nl_request_free(bytes, length);
    builder.message->length = builder.used;
    builder.message->next = completion;
    bool published = false;
    for (struct netlink_message *reply=message,*next;reply;reply=next) {
        next=reply->next;
        reply->next=NULL;
        reply->length = socket_filter_run(s->filter, reply->data, reply->length);
        if (!reply->length) {
            s->queued_bytes-=NL_MESSAGE_MAX; kernel_free(reply); continue;
        }
        if (s->tail) s->tail->next=reply; else s->head=reply;
        s->tail=reply;
        published = true;
    }
    if (published) {
        kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_NETLINK,
                                        (uintptr_t)s, POLLIN);
        kernel_poll_readiness_notify();
    }
    return (int)length;
}

/** @brief Receive one queued datagram after source output has been prepared.
 * @param file Retained OFD. @param data Writable destination. @param length Capacity.
 * @param flags Native flags. @param address Optional user source. @param address_length
 * User length pointer. @param source Optional staged source. @param source_length Optional
 * staged length. @param credentials Optional staged sender credentials.
 * @return Byte count, errno, or blocked marker. */
static int nl_receive(struct task_file *file,void *data,uint32_t length,uint32_t flags,
                      uint64_t address,uint64_t address_length,void *source,uint32_t *source_length,
                      struct ucred *credentials)
{
    struct netlink_socket *s=nl_socket(file);
    if (!s) return -LINUX_EBADF;
    if (flags & ~(MSG_DONTWAIT|MSG_PEEK|MSG_TRUNC|MSG_WAITALL)) return -LINUX_EOPNOTSUPP;
    if (s->overrun) { s->overrun=false; return -LINUX_ENOBUFS; }
    if (!s->head) {
        if ((file->flags & RELIEFOS_O_NONBLOCK) || (flags & MSG_DONTWAIT)) return -LINUX_EAGAIN;
        sched_sleep_current_until(time_ticks()+1);
        return KERNEL_SYSCALL_BLOCKED;
    }
    struct netlink_message *m=s->head;
    struct sockaddr_nl from={.nl_family=AF_NETLINK,.nl_pid=m->port,.nl_groups=m->groups};
    if (address) {
        uint32_t cap; int rc=socket_user_length(sched_current_task(),address_length,&cap); if (rc) return rc;
        if ((int32_t)cap<0) return -LINUX_EINVAL;
        uint32_t n=cap<sizeof(from) ? cap : sizeof(from);
        rc=socket_user_prepare(sched_current_task(),address,n,true); if (rc) return rc;
        if (n && !user_range_writable(address,n)) return -LINUX_EFAULT;
        if (n) __builtin_memcpy((void *)(uintptr_t)address,&from,n);
        *(uint32_t *)(uintptr_t)address_length=sizeof(from);
    }
    if (source && source_length) { __builtin_memcpy(source,&from,sizeof(from)); *source_length=sizeof(from); }
    if (credentials) *credentials=m->credentials;
    uint32_t copied=length<m->length ? length : m->length;
    if (copied) __builtin_memcpy(data,m->data,copied);
    int result=(flags & MSG_TRUNC) ? (int)m->length : (int)copied;
    if (!(flags & MSG_PEEK)) {
        bool was_writable = nl_queue_room(s, nl_message_charge(s, 0));
        s->head=m->next; if (!s->head) s->tail=NULL;
        s->queued_bytes-=nl_message_charge(s, m->length); kernel_free(m);
        if (!was_writable && nl_queue_room(s, nl_message_charge(s, 0)))
            kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_NETLINK,
                                            (uintptr_t)s, POLLOUT);
    }
    return result;
}

/** @brief Receive one netlink datagram with optional user source address.
 * @param file Retained OFD. @param data Output. @param length Capacity. @param flags Flags.
 * @param address User source. @param address_length User socklen. @return Bytes or errno. */
int task_netlink_recv(struct task_file *file,void *data,uint32_t length,uint32_t flags,
                      uint64_t address,uint64_t address_length)
{ return nl_receive(file,data,length,flags,address,address_length,NULL,NULL,NULL); }

/** @brief Receive into kernel-owned buffers for atomic staged user output.
 * @param file Retained OFD. @param data Kernel output. @param length Capacity. @param flags Flags.
 * @param source Optional source buffer. @param source_length Output size.
 * @param credentials Optional output for the datagram's sender credentials.
 * @return Bytes, negative errno or blocked marker. */
int task_netlink_recv_staged(struct task_file *file,void *data,uint32_t length,uint32_t flags,
                             void *source,uint32_t *source_length,struct ucred *credentials)
{ return nl_receive(file,data,length,flags,0,0,source,source_length,credentials); }

/** @brief Check the recipient's SO_PASSCRED setting.
 * @param file Retained socket description. @return True when enabled. */
bool task_netlink_passcred(const struct task_file *file)
{
    const struct netlink_socket *s = nl_socket(file);
    return s && s->passcred;
}

/** @brief Check the recipient's NETLINK_PKTINFO setting under execution ownership.
 * @param file Retained socket description. @return True when packet info is enabled. */
bool task_netlink_pktinfo(const struct task_file *file)
{
    const struct netlink_socket *s = nl_socket(file);
    return s && s->pktinfo;
}

/** @brief Return current socket readiness under execution ownership.
 * @param file Retained OFD. @param events Requested bits. @return Ready bits or POLLNVAL. */
short task_netlink_poll(const struct task_file *file,short events)
{
    struct netlink_socket *s=nl_socket(file);
    if (!s) return POLLNVAL;
    return (s->overrun ? POLLERR : 0) | (s->head ? events&POLLIN : 0) |
        (nl_queue_room(s, nl_message_charge(s, 0)) ? events&POLLOUT : 0);
}

/** @brief Return the next queued netlink datagram size.
 * @param file Retained OFD. @return Length, zero or EBADF. */
int task_netlink_available(const struct task_file *file)
{
    struct netlink_socket *s=nl_socket(file);
    return !s ? -LINUX_EBADF : s->head ? (int)s->head->length : 0;
}

/** @copydoc task_netlink_ioctl */
int task_netlink_ioctl(struct task_file *file, uint32_t request, uint64_t address)
{
    struct netlink_socket *s = nl_socket(file);
    if (!s) return -LINUX_EBADF;
    return net_interface_ioctl(s->net_ns, request, address);
}

/** @brief Free final socket ownership, its namespace, filter and queued datagrams.
 * @param file Final OFD. */
void task_netlink_release(struct task_file *file)
{
    struct netlink_socket *s=nl_socket(file);
    if (!s) return;
    struct netlink_socket **link=&netlink_sockets;
    while (*link && *link!=s) link=&(*link)->next;
    if (*link) *link=s->next;
#ifdef CONFIG_CFG80211
    if (s->protocol == NETLINK_GENERIC && s->bound) cfg80211_release_owner(s->net_ns, s->port);
    while (s->keys) {
        struct nl_deferred_key *key = s->keys;
        s->keys = key->next;
        struct net_interface *iface = net_interface_get(s->net_ns, key->ifindex);
        if (iface && iface->wlan && iface->wlan->conn->key.token == key->token)
            cfg80211_leave(iface->wlan);
        nl_key_free(key);
    }
    while (s->registrations) {
        struct nl_wlan_registration *entry = s->registrations;
        s->registrations = entry->next;
        kernel_free(entry);
    }
#endif
    if (s->protocol == NETLINK_ROUTE && s->groups) nl_forget_unsubscribed(s->net_ns);
    while (s->head) { struct netlink_message *m=s->head; s->head=m->next; kernel_free(m); }
    kernel_free(s->filter);
    put_net(s->net_ns);
    kernel_free(s); file->aux=0;
}

/** @brief Cancel a polling wait; timed waits retain no socket or user pointer.
 * @param file Socket OFD. @param task Task being cancelled. */
void task_netlink_cancel_wait(struct task_file *file,struct task_struct *task)
{ (void)file; (void)task; }

/** @brief Export a native socket address after validating both user outputs.
 * @param task Current task. @param address User destination. @param length User socklen.
 * @param value Native address. @return Zero or negative errno. */
static int nl_export_address(struct task_struct *task,uint64_t address,uint64_t length,
                             const struct sockaddr_nl *value)
{
    uint32_t cap; int rc=socket_user_length(task,length,&cap); if (rc) return rc;
    if ((int32_t)cap<0) return -LINUX_EINVAL;
    uint32_t n=cap<sizeof(*value) ? cap : sizeof(*value);
    rc=socket_user_prepare(task,address,n,true); if (rc) return rc;
    if (n && !user_range_writable(address,n)) return -LINUX_EFAULT;
    if (n) __builtin_memcpy((void *)(uintptr_t)address,value,n);
    *(uint32_t *)(uintptr_t)length=sizeof(*value); return 0;
}

/** @brief Set netlink receive metadata or export the supported membership bitmap.
 * @param task Current caller under execution ownership. @param s Socket state.
 * @param setting Select setsockopt. @param option SOL_NETLINK option number.
 * @param address User option value. @param length Value size or user socklen pointer.
 * @return Zero, negative errno or a user-memory preparation retry marker.
 * @note Short packet-info setters disable the option. Getters require a full int.
 * Membership queries copy complete words and report the required bitmap size.
 */
static int nl_protocol_option(struct task_struct *task, struct netlink_socket *s, bool setting,
                              uint64_t option, uint64_t address, uint64_t length)
{
    bool *flag = NULL;
    switch (option) {
    case NETLINK_PKTINFO: flag = &s->pktinfo; break;
    case NETLINK_CAP_ACK: flag = &s->cap_ack; break;
    case NETLINK_EXT_ACK: flag = &s->ext_ack; break;
    case NETLINK_NO_ENOBUFS: flag = &s->no_enobufs; break;
    }
    if (setting) {
        if ((int32_t)length < 0) return -LINUX_EINVAL;
        if (flag) {
            int32_t enable = 0;
            if (length >= sizeof(enable)) {
                int rc = socket_user_import(task, address, &enable, sizeof(enable));
                if (rc) return rc;
            }
            *flag = enable != 0;
            return 0;
        }
        if (option != NETLINK_ADD_MEMBERSHIP && option != NETLINK_DROP_MEMBERSHIP)
            return -LINUX_ENOPROTOOPT;
        if (length < sizeof(uint32_t)) return -LINUX_EINVAL;
        uint32_t group;
        int rc = socket_user_import(task, address, &group, sizeof(group));
        if (rc) return rc;
        uint32_t maximum = s->protocol == NETLINK_ROUTE ? RTNLGRP_MAX : 32;
        if (!group || group > maximum) return -LINUX_EINVAL;
        uint64_t mask = 1ULL << (group - 1);
        if (s->protocol == NETLINK_GENERIC)
            return nl_set_groups(s, option == NETLINK_ADD_MEMBERSHIP ? s->groups | mask : s->groups & ~mask);
        if (!(mask & (s->protocol == NETLINK_ROUTE ? NL_ROUTE_GROUPS : NL_UEVENT_GROUPS)))
            return -LINUX_EOPNOTSUPP;
        rc = nl_set_groups(s, option == NETLINK_ADD_MEMBERSHIP ? s->groups | mask : s->groups & ~mask);
        if (!rc) s->memberships_initialized = true;
        return rc;
    }
    uint32_t capacity;
    int rc = socket_user_length(task, length, &capacity);
    if (rc) return rc;
    if ((int32_t)capacity < 0) return -LINUX_EINVAL;
    uint64_t value;
    uint32_t copied, required;
    if (flag) {
        if (capacity < sizeof(uint32_t)) return -LINUX_EINVAL;
        value = *flag;
        copied = required = sizeof(uint32_t);
    } else if (option == NETLINK_LIST_MEMBERSHIPS) {
        value = s->groups;
        uint32_t bitmap_size = s->protocol == NETLINK_ROUTE ? sizeof(value) : sizeof(uint32_t);
        required = s->memberships_initialized ? bitmap_size : 0;
        copied = capacity < required ? capacity - capacity % sizeof(uint32_t) : required;
    } else return -LINUX_ENOPROTOOPT;
    rc = socket_user_prepare(task, address, copied, true);
    if (rc) return rc;
    if (copied && !user_range_writable(address, copied)) return -LINUX_EFAULT;
    if (copied) __builtin_memcpy((void *)(uintptr_t)address, &value, copied);
    *(uint32_t *)(uintptr_t)length = required;
    return 0;
}

/** @brief Dispatch socket creation, bind, connect, name and supported options.
 * @param number Native syscall. @param a0 First argument. @param a1 Second argument.
 * @param a2 Third argument. @param a3 Fourth argument. @param a4 Fifth argument.
 * @param a5 Sixth argument. @return Syscall result or negative errno.
 * @note SO_REUSEADDR stores per-socket state without allowing duplicate ports.
 * SO_SNDBUF/SO_RCVBUF clamp unsigned requests before doubling, enforce minima,
 * and preserve queued messages when shrinking. Getters return effective sizes.
 * SO_RCVBUFFORCE accepts a larger receive budget from initial-namespace
 * CAP_NET_ADMIN without allocating that budget up front.
 * Published sockets retain their creating namespace after FD allocation succeeds.
 * Filter replacement is published only after the candidate is fully validated. */
int64_t syscall_netlink(uint64_t number,uint64_t a0,uint64_t a1,uint64_t a2,
                        uint64_t a3,uint64_t a4,uint64_t a5)
{
    (void)a5;
    struct task_struct *task=sched_current_task();
    if (!task) return -LINUX_ESRCH;
    if (number==__NR_socket) {
        int type=(int)a1&15;
        if (a0!=AF_NETLINK) return -LINUX_EAFNOSUPPORT;
        if (a1 & ~(uint64_t)(15|SOCK_NONBLOCK|SOCK_CLOEXEC)) return -LINUX_EINVAL;
        if (type!=SOCK_RAW && type!=SOCK_DGRAM) return -LINUX_ESOCKTNOSUPPORT;
        if (a2 != NETLINK_ROUTE && a2 != NETLINK_KOBJECT_UEVENT && a2 != NETLINK_GENERIC)
            return -LINUX_EPROTONOSUPPORT;
        struct netlink_socket *s=kernel_malloc(sizeof(*s)); if (!s) return -LINUX_ENOMEM;
        struct task_file *file; int fd=task_allocate_fd(task,0,&file);
        if (fd<0) { kernel_free(s); return fd; }
        *s=(struct netlink_socket){.next=netlink_sockets,.net_ns=get_net(task->nsproxy->net_ns),
            .type=type,.protocol=(int)a2,.sndbuf=NL_BUFFER_DEFAULT,
            .rcvbuf=NL_BUFFER_DEFAULT}; netlink_sockets=s;
        file->flags=TASK_FILE_FLAG_SOCKET|TASK_FILE_FLAG_SOCKET_INET|RELIEFOS_O_RDWR|
                    ((a1&SOCK_NONBLOCK) ? RELIEFOS_O_NONBLOCK : 0);
        task_fd_set_descriptor_flags(task, fd, (a1&SOCK_CLOEXEC) ? RELIEFOS_FD_CLOEXEC : 0);
        file->kind=TASK_FILE_KIND_NETLINK; file->aux=(uintptr_t)s;
        task_socket_inode_init(file, task, (5ULL << 60) | (++netlink_ino & ((1ULL << 60) - 1)));
        file->node.type=RELIEFOS_FS_TYPE_DEVICE; return fd;
    }
#ifdef CONFIG_SWAP
    struct task_file *file=task_file_for_io(task,(int32_t)a0);
#else
    struct task_file *file=task_file_for_fd(task,(int32_t)a0);
#endif
    struct netlink_socket *s=nl_socket(file); if (!s) return -LINUX_EBADF;
    if (number==__NR_bind || number==__NR_connect) {
        if ((int32_t)a2<0 || a2<sizeof(struct sockaddr_nl)) return -LINUX_EINVAL;
        struct sockaddr_nl input; int rc=socket_user_import(task,a1,&input,sizeof(input)); if (rc) return rc;
        if (input.nl_family!=AF_NETLINK) return -LINUX_EAFNOSUPPORT;
        if (number==__NR_connect) {
            if (input.nl_pid || input.nl_groups) return -LINUX_ECONNREFUSED;
            rc=nl_autobind(s,task); if (rc) return rc;
            s->connected=true; return 0;
        }
        if (s->bound) return -LINUX_EINVAL;
        if (input.nl_pid && nl_port_used(input.nl_pid,s)) return -LINUX_EADDRINUSE;
        rc=nl_set_groups(s,input.nl_groups); if (rc) return rc;
        if (!input.nl_pid) {
            rc=nl_autobind(s,task);
            if (rc) (void)nl_set_groups(s,0);
            return rc;
        }
        s->bound=true; s->port=input.nl_pid; return 0;
    }
    if (number==__NR_getsockname || number==__NR_getpeername) {
        struct sockaddr_nl result={.nl_family=AF_NETLINK,
            .nl_pid=number==__NR_getsockname && s->bound ? s->port : 0,
            .nl_groups=number==__NR_getsockname ? s->groups : 0};
        return nl_export_address(task,a1,a2,&result);
    }
    if (number==__NR_setsockopt || number==__NR_getsockopt) {
        if (a1 == SOL_NETLINK)
            return nl_protocol_option(task, s, number == __NR_setsockopt, a2, a3, a4);
        if (a1!=SOL_SOCKET) return -LINUX_ENOPROTOOPT;
        if (number == __NR_setsockopt) {
            if (a2 == SO_ATTACH_FILTER) {
                struct socket_filter *filter;
                int rc = socket_filter_import(task, a3, a4, &filter);
                if (rc) return rc;
                kernel_free(s->filter);
                s->filter = filter;
                return 0;
            }
            if (a2 == SO_DETACH_FILTER) {
                if ((int32_t)a4 < (int32_t)sizeof(int32_t)) return -LINUX_EINVAL;
                int32_t ignored;
                int rc = socket_user_import(task, a3, &ignored, sizeof(ignored));
                if (rc) return rc;
                if (!s->filter) return -LINUX_ENOENT;
                kernel_free(s->filter);
                s->filter = NULL;
                return 0;
            }
            bool forced = a2 == SO_RCVBUFFORCE;
            if (a2 != SO_REUSEADDR && a2 != SO_SNDBUF && a2 != SO_RCVBUF && !forced &&
                (a2 != SO_PASSCRED || s->protocol != NETLINK_KOBJECT_UEVENT))
                return -LINUX_ENOPROTOOPT;
            if ((int32_t)a4 < (int32_t)sizeof(int32_t))
                return -LINUX_EINVAL;
            int32_t value;
            int ret = socket_user_import(task, a3, &value, sizeof(value));
            if (ret) return ret;
            if (a2 == SO_SNDBUF || a2 == SO_RCVBUF || forced) {
                if (forced && !(task_initial_capabilities(task) & (1ULL << CAP_NET_ADMIN)))
                    return -LINUX_EPERM;
                bool was_writable = nl_queue_room(s, nl_message_charge(s, 0));
                uint32_t limit = forced ? INT32_MAX / 2u : NL_BUFFER_REQUEST_MAX;
                uint32_t size = forced && value < 0 ? 0 : (uint32_t)value;
                if (size > limit) size = limit;
                size *= 2u;
                uint32_t minimum = a2 == SO_SNDBUF ? NL_SNDBUF_MIN : NL_RCVBUF_MIN;
                if (size < minimum) size = minimum;
                if (a2 == SO_SNDBUF) s->sndbuf = size;
                else s->rcvbuf = size;
                if (a2 != SO_SNDBUF && !was_writable &&
                    nl_queue_room(s, nl_message_charge(s, 0)))
                    kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_NETLINK,
                                                    (uintptr_t)s, POLLOUT);
                kernel_poll_readiness_notify();
            } else if (a2 == SO_REUSEADDR) s->reuse_address = value != 0;
            else s->passcred = value != 0;
            return 0;
        }
        int32_t value;
        if (a2==SO_TYPE) value=s->type;
        else if (a2==SO_DOMAIN) value=AF_NETLINK;
        else if (a2==SO_PROTOCOL) value=s->protocol;
        else if (a2==SO_REUSEADDR) value=s->reuse_address;
        else if (a2==SO_SNDBUF) value=(int32_t)s->sndbuf;
        else if (a2==SO_RCVBUF) value=(int32_t)s->rcvbuf;
        else if (a2==SO_PASSCRED && s->protocol == NETLINK_KOBJECT_UEVENT) value=s->passcred;
        else if (a2==SO_ERROR) value=s->overrun ? LINUX_ENOBUFS : 0;
        else return -LINUX_ENOPROTOOPT;
        uint32_t cap; int rc=socket_user_length(task,a4,&cap); if (rc) return rc;
        if ((int32_t)cap<0) return -LINUX_EINVAL;
        uint32_t n=cap<sizeof(value) ? cap : sizeof(value);
        rc=socket_user_prepare(task,a3,n,true); if (rc) return rc;
        if (n && !user_range_writable(a3,n)) return -LINUX_EFAULT;
        if (n) __builtin_memcpy((void *)(uintptr_t)a3,&value,n);
        *(uint32_t *)(uintptr_t)a4=n;
        if (a2==SO_ERROR) s->overrun=false;
        return 0;
    }
    return -LINUX_EOPNOTSUPP;
}
