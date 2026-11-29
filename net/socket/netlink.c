/* SPDX-License-Identifier: Apache-2.0 */
#include "filter.h"
#include <reliefnt/devfs.h>
/* Netlink state is owned by the ordinary kernel execution context. */
#include <reliefnt/netlink.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net.h>
#include <reliefnt/net_device.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/futex.h>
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
#include <linux/if.h>
#include <linux/ipv6_route.h>
#include <linux/poll.h>
#include <linux/rtnetlink.h>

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
struct netlink_message {
    struct netlink_message *next;
    uint32_t length, groups, port;
    struct ucred credentials;
    uint8_t data[];
};
struct netlink_socket {
    struct netlink_socket *next;
    struct net_namespace *net_ns; /* Owned creating scope, independent of the FD holder. */
    struct netlink_message *head, *tail;
    struct socket_filter *filter;
    uint32_t port, queued_bytes, groups;
    uint32_t sndbuf, rcvbuf;
    int type, protocol;
    bool bound, connected, overrun, passcred;
    bool pktinfo, memberships_initialized;
    bool reuse_address; /* Socket option state; port ownership is unchanged. */
};
struct nl_builder {
    struct netlink_message *message, *completion;
    struct net_namespace *net_ns; /* Borrowed from the request's retained socket. */
    uint32_t used, port;
};
static struct netlink_socket *netlink_sockets;
static uint32_t netlink_auto_port = 0x80000000u;
static uint64_t netlink_ino;
static uint64_t uevent_seqnum;
struct nl_link_state {
    uint32_t index;
    char name[NET_IF_NAME_LEN];
    uint8_t mac[6];
    bool up, active;
};
/** @brief Change baseline borrowed from a namespace's retained route subscribers. */
struct nl_snapshot {
    struct nl_snapshot *next;
    struct net_namespace *net_ns;
    struct net_ipv6_address *addresses;
    struct net_ipv6_route *routes;
    struct nl_link_state *links;
    uint32_t address_count, route_count, link_count;
};
static struct nl_snapshot *nl_snapshots;
#define NL_SUPPORTED_GROUPS (RTMGRP_LINK|RTMGRP_IPV6_IFADDR|RTMGRP_IPV6_ROUTE)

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
static int nl_autobind(struct netlink_socket *s, const struct task *task)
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
static void *nl_begin(struct nl_builder *b, uint16_t type, uint16_t flags,
                      uint32_t seq, uint32_t body)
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
static int nl_attr(struct nl_builder *b, uint32_t start, uint16_t type,
                   const void *data, uint32_t length)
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

/** @brief Emit success or failure with the original request header.
 * @param b Builder. @param request Checked original request. @param error Native negative errno.
 * @return Zero or ENOBUFS. Error replies include the original request payload. */
static int nl_error(struct nl_builder *b, const struct nlmsghdr *request, int error)
{
    uint32_t extra = error ? request->nlmsg_len - sizeof(*request) : 0;
    struct nlmsgerr *reply = nl_begin(b, NLMSG_ERROR, 0, request->nlmsg_seq, sizeof(*reply) + extra);
    if (!reply) return -LINUX_ENOBUFS;
    reply->error = error;
    reply->msg = *request;
    if (extra) __builtin_memcpy(reply + 1, (const uint8_t *)request + sizeof(*request), extra);
    return 0;
}

/** @brief Terminate a multipart dump with its native status word.
 * @param b Builder. @param seq Request sequence. @return Zero or ENOBUFS. */
static int nl_done(struct nl_builder *b, uint32_t seq)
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
 * @param b Builder. @param seq Sequence. @param index Interface index.
 * @param multi Multipart flag. @param type Native event. @param link Copied link.
 * @return Zero or ENOBUFS. */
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
        (link->up && link->active ? IFF_RUNNING : 0) |
        (link->active ? 0x10000u : 0);
    if (index == NET_IF_LOOPBACK && !link->up) m->ifi_flags = IFF_LOOPBACK;
    m->ifi_change = UINT32_MAX;
    uint32_t mtu = index == 1 ? 65536 : 1500;
    uint8_t zero[6] = {0}, broadcast[6] = {255,255,255,255,255,255};
    if (nl_attr(b,start,IFLA_IFNAME,link->name,__builtin_strlen(link->name)+1) ||
        nl_attr(b,start,IFLA_MTU,&mtu,sizeof(mtu)) ||
        nl_attr(b,start,IFLA_ADDRESS,index == 1 ? zero : link->mac,6) ||
        nl_attr(b,start,IFLA_BROADCAST,index == 1 ? zero : broadcast,6)) return -LINUX_ENOBUFS;
    return 0;
}

/** @brief Emit a live interface with current hardware state.
 * @param b Builder. @param seq Sequence. @param index Interface index.
 * @param multi Multipart flag. @return Zero or errno. */
static int nl_link(struct nl_builder *b, uint32_t seq, int index, bool multi)
{
    struct nl_link_state link = {.index=(uint32_t)index};
    if (!net_interface_name(b->net_ns, link.index,link.name)) return -LINUX_ENODEV;
    link.up = net_interface_is_up(b->net_ns, link.index);
    if (link.index != NET_IF_LOOPBACK) {
        struct e1000_info info = {0}; netdev_get_info(link.index,&info);
        link.active = info.active != 0;
        __builtin_memcpy(link.mac,info.mac,sizeof(link.mac));
    }
    return nl_link_snapshot(b,seq,multi,RTM_NEWLINK,&link);
}

/** @brief Emit one IPv4 address using its actual configured mask.
 * @param b Builder. @param seq Sequence. @param index Interface. @param address Host-order IP.
 * @param prefix Prefix length. @param broadcast Host-order broadcast. @return Zero or errno. */
static int nl_address4(struct nl_builder *b, uint32_t seq, uint32_t index,
                       uint32_t address, uint8_t prefix, uint32_t broadcast)
{
    uint32_t start = b->used, ip = __builtin_bswap32(address), br = __builtin_bswap32(broadcast);
    struct ifaddrmsg *m = nl_begin(b, RTM_NEWADDR, NLM_F_MULTI, seq, sizeof(*m));
    if (!m) return -LINUX_ENOBUFS;
    *m = (struct ifaddrmsg){.ifa_family=AF_INET,.ifa_prefixlen=prefix,.ifa_flags=IFA_F_PERMANENT,
        .ifa_scope=index==1 ? RT_SCOPE_HOST : RT_SCOPE_UNIVERSE,.ifa_index=index};
    char name[NET_IF_NAME_LEN];
    if (!net_interface_name(b->net_ns, index,name)) return -LINUX_ENODEV;
    if (nl_attr(b,start,IFA_ADDRESS,&ip,4) || nl_attr(b,start,IFA_LOCAL,&ip,4) ||
        nl_attr(b,start,IFA_LABEL,name,__builtin_strlen(name)+1) ||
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
        nl_attr(b,start,IFA_FLAGS,&a->flags,4) || nl_attr(b,start,IFA_CACHEINFO,&cache,sizeof(cache)))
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
        .rtm_table=RT_TABLE_MAIN,.rtm_protocol=(route->flags & RTF_ADDRCONF) ? RTPROT_RA : RTPROT_BOOT,
        .rtm_scope=gateway ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK,.rtm_type=RTN_UNICAST};
    if ((route->prefix_length && nl_attr(b,start,RTA_DST,&route->destination,16)) ||
        nl_attr(b,start,RTA_OIF,&route->ifindex,4) ||
        (gateway && nl_attr(b,start,RTA_GATEWAY,&route->gateway,16)) ||
        nl_attr(b,start,RTA_PRIORITY,&route->metric,4)) return -LINUX_ENOBUFS;
    return 0;
}

/** @brief Emit an IPv4 route from existing core configuration.
 * @param b Builder. @param seq Sequence. @param destination Host-order network.
 * @param prefix Prefix length. @param gateway Host-order gateway. @param index Interface.
 * @return Zero or ENOBUFS. */
static int nl_route4(struct nl_builder *b, uint32_t seq, uint32_t destination,
                     uint8_t prefix, uint32_t gateway, uint32_t index, uint32_t metric)
{
    uint32_t start=b->used, dst=__builtin_bswap32(destination), gw=__builtin_bswap32(gateway);
    struct rtmsg *m=nl_begin(b,RTM_NEWROUTE,NLM_F_MULTI,seq,sizeof(*m));
    if (!m) return -LINUX_ENOBUFS;
    *m=(struct rtmsg){.rtm_family=AF_INET,.rtm_dst_len=prefix,.rtm_table=RT_TABLE_MAIN,
        .rtm_protocol=RTPROT_KERNEL,.rtm_scope=gateway ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK,
        .rtm_type=RTN_UNICAST};
    if ((prefix && nl_attr(b,start,RTA_DST,&dst,4)) || nl_attr(b,start,RTA_OIF,&index,4) ||
        (gateway && nl_attr(b,start,RTA_GATEWAY,&gw,4)) ||
        nl_attr(b,start,RTA_PRIORITY,&metric,4)) return -LINUX_ENOBUFS;
    return 0;
}

/** @brief Copy the current address snapshot without retaining protocol pointers.
 * @param ns Borrowed network, NULL for the initial network.
 * @param out Receives owned array or NULL. @param count Receives element count.
 * @return Zero or allocation/budget error. */
static int nl_addresses(struct net_namespace *ns, struct net_ipv6_address **out, uint32_t *count)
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
static int nl_routes(struct net_namespace *ns, struct net_ipv6_route **out, uint32_t *count)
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
static int nl_links(struct net_namespace *ns, struct nl_link_state **out, uint32_t *count)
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
        struct nl_link_state *link=&links[used++];
        __builtin_memset(link,0,sizeof(*link)); link->index=index;
        if (!net_interface_name(ns, index,link->name)) { kernel_free(links); return -LINUX_EAGAIN; }
        link->up=net_interface_is_up(ns, index);
        if (index!=NET_IF_LOOPBACK) {
            struct e1000_info info={0}; netdev_get_info(index,&info);
            link->active=info.active!=0; __builtin_memcpy(link->mac,info.mac,sizeof(link->mac));
        }
    }
    *out=links; *count=used; return 0;
}

/** @brief Find a namespace's baseline under network execution ownership.
 * @param ns Borrowed scope, NULL for the initial network.
 * @return Borrowed snapshot, or NULL when no subscriber has established one. */
static struct nl_snapshot *nl_find_snapshot(struct net_namespace *ns)
{
    for (struct nl_snapshot *snapshot = nl_snapshots; snapshot; snapshot = snapshot->next)
        if (snapshot->net_ns == ns) return snapshot;
    return NULL;
}

/** @brief Retire a namespace's owned baseline after its last subscriber leaves.
 * @param ns Borrowed scope, still retained by the departing socket. */
static void nl_forget_snapshot(struct net_namespace *ns)
{
    struct nl_snapshot **slot = &nl_snapshots;
    while (*slot && (*slot)->net_ns != ns) slot = &(*slot)->next;
    if (!*slot) return;
    struct nl_snapshot *snapshot = *slot;
    *slot = snapshot->next;
    kernel_free(snapshot->addresses);
    kernel_free(snapshot->routes);
    kernel_free(snapshot->links);
    kernel_free(snapshot);
}

/** @brief Capture a complete baseline before admitting a scope's first subscriber.
 * @param ns Borrowed creating network, retained by the prospective subscriber.
 * @return Zero or allocation error. Failure leaves the registry unchanged. */
static int nl_initial_snapshot(struct net_namespace *ns)
{
    if (nl_find_snapshot(ns)) return 0;
    struct nl_snapshot *snapshot = kernel_malloc(sizeof(*snapshot));
    if (!snapshot) return -LINUX_ENOMEM;
    *snapshot = (struct nl_snapshot){.net_ns = ns};
    int rc = nl_addresses(ns, &snapshot->addresses, &snapshot->address_count);
    if (!rc) rc = nl_routes(ns, &snapshot->routes, &snapshot->route_count);
    if (!rc) rc = nl_links(ns, &snapshot->links, &snapshot->link_count);
    if (rc) {
        kernel_free(snapshot->addresses);
        kernel_free(snapshot->routes);
        kernel_free(snapshot->links);
        kernel_free(snapshot);
        return rc;
    }
    snapshot->next = nl_snapshots;
    nl_snapshots = snapshot;
    return 0;
}

/** @brief Release an unused baseline while a departing socket still pins its scope.
 * @param ns Borrowed scope. Other namespaces' subscribers are independent. */
static void nl_forget_unsubscribed(struct net_namespace *ns)
{
    for (struct netlink_socket *s = netlink_sockets; s; s = s->next)
        if (s->net_ns == ns && s->protocol == NETLINK_ROUTE && s->groups) return;
    nl_forget_snapshot(ns);
}

/** @brief Change membership transactionally, retaining an initialized query bitmap.
 * Route subscribers share a baseline within their creating network.
 * @param s Subscriber. @param groups New Linux group mask. @return Zero or errno. */
static int nl_set_groups(struct netlink_socket *s, uint32_t groups)
{
    if (s->protocol == NETLINK_KOBJECT_UEVENT) {
        if (groups & ~NL_UEVENT_GROUPS)
            return -LINUX_EOPNOTSUPP;
        s->groups = groups;
        s->memberships_initialized |= groups != 0;
        return 0;
    }
    if (groups & ~NL_SUPPORTED_GROUPS) return -LINUX_EOPNOTSUPP;
    if (groups) { int rc=nl_initial_snapshot(s->net_ns); if (rc) return rc; }
    s->groups=groups;
    s->memberships_initialized |= groups != 0;
    if (!groups) nl_forget_unsubscribed(s->net_ns);
    return 0;
}

/** @brief Report notification loss only to subscribers in the affected network.
 * @param ns Borrowed network scope. @param group Linux multicast group bit. */
static void nl_overrun(struct net_namespace *ns, uint32_t group)
{
    for (struct netlink_socket *s=netlink_sockets;s;s=s->next)
        if (s->net_ns == ns && s->protocol == NETLINK_ROUTE && (s->groups & group)) s->overrun=true;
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
    if (!nl_queue_room(s, NL_MESSAGE_MAX))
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
    s->queued_bytes += NL_MESSAGE_MAX;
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
 */
static void nl_multicast(struct net_namespace *ns, int protocol, uint32_t group, const void *data, uint32_t length,
                         const struct netlink_socket *sender, const struct ucred *credentials)
{
    bool notified = false;
    bool global_device_event = !sender && protocol == NETLINK_KOBJECT_UEVENT;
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
        if (result < 0)
            s->overrun = true;
        notified |= result != 0;
    }
    if (notified)
        kernel_poll_readiness_notify();
}

/** @copydoc netlink_uevent_change */
void netlink_uevent_change(const char *devpath, const char *subsystem,
                         const char *properties, uint32_t length)
{
    devtmpfs_notify();
    char payload[512];
    struct text_stream stream = {.buffer = payload, .capacity = sizeof(payload)};
    static const char action[] = "\0ACTION=change\0DEVPATH=";
    static const char system[] = "\0SUBSYSTEM=";
    text_string(&stream, "change@");
    text_string(&stream, devpath);
    text_bytes(&stream, action, sizeof(action) - 1);
    text_string(&stream, devpath);
    text_bytes(&stream, system, sizeof(system) - 1);
    text_string(&stream, subsystem);
    text_bytes(&stream, "", 1);
    text_bytes(&stream, properties, length);
    text_string(&stream, "SEQNUM=");
    text_unsigned(&stream, ++uevent_seqnum);
    text_bytes(&stream, "", 1);
    if (stream.position <= sizeof(payload))
        nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, NL_UEVENT_KERNEL_GROUP, payload, stream.written, NULL, NULL);
}
EXPORT_SYMBOL(netlink_uevent_change);

/** @brief Compare address identity independently of its mutable flags/lifetime.
 * @param a First snapshot. @param b Second snapshot. @return True for the same address. */
static bool nl_same_address(const struct net_ipv6_address *a,const struct net_ipv6_address *b)
{ return a->ifindex==b->ifindex && !__builtin_memcmp(&a->address,&b->address,16); }

/** @brief Compare all exposed state of the same address.
 * @param a First snapshot. @param b Second snapshot. @return True if unchanged. */
static bool nl_equal_address(const struct net_ipv6_address *a,const struct net_ipv6_address *b)
{
    return nl_same_address(a,b) && a->prefix_length==b->prefix_length && a->flags==b->flags &&
        a->scope==b->scope && a->preferred_until==b->preferred_until && a->valid_until==b->valid_until;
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
{ return nl_same_route(a,b) && a->metric==b->metric && a->flags==b->flags && a->valid_until==b->valid_until; }

/** @brief Queue a bounded namespace-scoped event for its subscribed OFDs.
 * @param ns Borrowed network, NULL for the initial network.
 * @param group Linux group bit. @param type Message type. @param value Copied address,
 * route or interface snapshot according to group. */
static void nl_publish(struct net_namespace *ns, uint32_t group,uint16_t type,const void *value)
{
    bool interested=false;
    for (struct netlink_socket *s=netlink_sockets;s;s=s->next)
        if (s->net_ns == ns && s->protocol == NETLINK_ROUTE && (s->groups & group)) { interested=true; break; }
    if (!interested) return;
    struct netlink_message *message=kernel_malloc(sizeof(*message)+NL_MESSAGE_MAX);
    if (!message) { nl_overrun(ns, group); return; }
    struct nl_builder b={.message=message,.net_ns=ns};
    int rc=group==RTMGRP_IPV6_IFADDR ? nl_address6(&b,0,value,type,false) :
           group==RTMGRP_IPV6_ROUTE ? nl_route6(&b,0,value,type,false) :
           nl_link_snapshot(&b,0,false,type,value);
    if (rc) { kernel_free(message); nl_overrun(ns, group); return; }
    nl_multicast(ns, NETLINK_ROUTE, group, message->data, b.used, NULL, NULL);
    kernel_free(message);
}

/** @copydoc netlink_network_changed */
void netlink_network_changed(struct net_namespace *ns)
{
    struct nl_snapshot *snapshot = nl_find_snapshot(ns);
    if (!snapshot) return;
    struct net_ipv6_address *addresses; struct net_ipv6_route *routes;
    struct nl_link_state *links;
    uint32_t acount, rcount, lcount;
    int rc=nl_addresses(ns, &addresses,&acount);
    if (rc) { nl_overrun(ns, NL_SUPPORTED_GROUPS); return; }
    rc=nl_routes(ns, &routes,&rcount);
    if (rc) { kernel_free(addresses); nl_overrun(ns, NL_SUPPORTED_GROUPS); return; }
    rc=nl_links(ns, &links,&lcount);
    if (rc) { kernel_free(addresses); kernel_free(routes); nl_overrun(ns, NL_SUPPORTED_GROUPS); return; }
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
            __builtin_memcmp(old->mac,links[i].mac,sizeof(old->mac)) ||
            __builtin_strcmp(old->name,links[i].name))
            nl_publish(ns, RTMGRP_LINK,RTM_NEWLINK,&links[i]);
    }
    kernel_free(snapshot->addresses); kernel_free(snapshot->routes); kernel_free(snapshot->links);
    snapshot->addresses=addresses; snapshot->address_count=acount;
    snapshot->routes=routes; snapshot->route_count=rcount;
    snapshot->links=links; snapshot->link_count=lcount;
}

/** @copydoc netlink_ipv6_changed */
void netlink_ipv6_changed(struct net_namespace *ns)
{
    netlink_network_changed(ns);
}

/** @brief Render a link, address or route dump from current network state.
 * @param b Builder. @param h Checked request. @return Zero or negative errno. */
static int nl_dump(struct nl_builder *b, const struct nlmsghdr *h)
{
    uint32_t payload = h->nlmsg_len - sizeof(*h);
    bool multi = (h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
    if (h->nlmsg_type == RTM_GETLINK) {
        if (!payload || (!multi && payload < sizeof(struct ifinfomsg))) return -LINUX_EINVAL;
        struct ifinfomsg req={0};
        __builtin_memcpy(&req,h+1,payload < sizeof(req) ? payload : sizeof(req));
        if (req.ifi_family != AF_UNSPEC && req.ifi_family != AF_PACKET &&
            req.ifi_family != AF_INET && req.ifi_family != AF_INET6) return -LINUX_EAFNOSUPPORT;
        if (!multi) {
            if (req.ifi_index <= 0 || !net_interface_exists(b->net_ns, (uint32_t)req.ifi_index)) return -LINUX_ENODEV;
            return nl_link(b,h->nlmsg_seq,req.ifi_index,false);
        }
        for (uint32_t index=net_interface_next(b->net_ns, 0);index;index=net_interface_next(b->net_ns, index)) {
            int rc=nl_link(b,h->nlmsg_seq,(int)index,true); if (rc) return rc;
        }
        return nl_done(b,h->nlmsg_seq);
    }
    if (!multi) return -LINUX_EOPNOTSUPP;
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
                uint32_t broadcast=iface ? iface->broadcast : 0;
                rc=nl_address4(b,h->nlmsg_seq,index,config.local_ip,nl_prefix4(config.subnet_mask),broadcast);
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
        uint32_t count=net_ipv4_routes(b->net_ns, NULL,0);
        if (count > NL_MESSAGE_MAX / sizeof(struct net_ipv4_route)) return -LINUX_ENOBUFS;
        struct net_ipv4_route *entries=count ? kernel_malloc((size_t)count*sizeof(*entries)) : NULL;
        if (count && !entries) return -LINUX_ENOMEM;
        if (net_ipv4_routes(b->net_ns, entries,count)>count) { kernel_free(entries); return -LINUX_EAGAIN; }
        for (uint32_t i=0;i<count && !rc;++i)
            rc=nl_route4(b,h->nlmsg_seq,entries[i].destination,nl_prefix4(entries[i].mask),
                         entries[i].gateway,entries[i].ifindex,entries[i].metric);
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

/** @brief Decode a fully bounded attribute sequence and reject duplicates.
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
        if (a->rta_type >= slots) return -LINUX_EOPNOTSUPP;
        if (attrs[a->rta_type]) return -LINUX_EINVAL;
        attrs[a->rta_type]=a;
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

/** @brief Apply an authorized administrative change to one network's interface.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param h Validated request header and bounded attributes.
 * @return Zero or negative errno. Changes notify this network's subscribers.
 */
static int nl_change_link(struct net_namespace *ns, const struct nlmsghdr *h)
{
    if (h->nlmsg_len < sizeof(*h)+sizeof(struct ifinfomsg)) return -LINUX_EINVAL;
    struct ifinfomsg req;
    __builtin_memcpy(&req,h+1,sizeof(req));
    if (req.ifi_family!=AF_UNSPEC && req.ifi_family!=AF_PACKET &&
        req.ifi_family!=AF_INET && req.ifi_family!=AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (req.ifi_index<0) return -LINUX_EINVAL;
    if (req.ifi_change & ~IFF_UP) return -LINUX_EOPNOTSUPP;
    const struct rtattr *attrs[17]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(req),
                          h->nlmsg_len-sizeof(*h)-sizeof(req),attrs,17);
    if (rc) return rc;
    for (unsigned i=0;i<17;++i)
        if (attrs[i] && i!=IFLA_IFNAME && i!=IFLA_MTU) return -LINUX_EOPNOTSUPP;
    uint32_t index=(uint32_t)req.ifi_index;
    if (attrs[IFLA_IFNAME]) {
        uint32_t n=attrs[IFLA_IFNAME]->rta_len-sizeof(struct rtattr);
        const char *input=(const char *)(attrs[IFLA_IFNAME]+1);
        if (!n || n>NET_IF_NAME_LEN) return -LINUX_EINVAL;
        bool terminated=false;
        for (uint32_t i=0;i<n;++i) if (!input[i]) { terminated=true; break; }
        if (!terminated) return -LINUX_EINVAL;
        char name[NET_IF_NAME_LEN]={0};
        __builtin_memcpy(name,input,n);
        uint32_t named=net_interface_index(ns, name);
        if (!index) index=named;
        else if (named!=index) return -LINUX_EOPNOTSUPP;
    }
    if (!index) return attrs[IFLA_IFNAME] ? -LINUX_ENODEV : -LINUX_EINVAL;
    if (!net_interface_exists(ns, index)) return -LINUX_ENODEV;
    if (attrs[IFLA_MTU]) {
        uint32_t mtu;
        rc=nl_copy_attr(attrs[IFLA_MTU],&mtu,sizeof(mtu)); if (rc) return rc;
        if (mtu!=(index==NET_IF_LOOPBACK ? 65536u : 1500u)) return -LINUX_EOPNOTSUPP;
    }
    if (req.ifi_change & IFF_UP) {
        bool up=(req.ifi_flags & IFF_UP)!=0;
        if (net_interface_is_up(ns, index)!=up) {
            rc=net_interface_set_up(ns, index,up); if (rc) return rc;
            netlink_network_changed(ns);
        }
    }
    return 0;
}

/** @brief Apply an authorized primary IPv4 address request within one network.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param h Validated request header and bounded attributes.
 * @param req Copied address record selecting the interface.
 * @param remove True to delete the matching address.
 * @return Zero or negative errno. Validation failure preserves configuration.
 */
static int nl_change_address4(struct net_namespace *ns, const struct nlmsghdr *h, const struct ifaddrmsg *req, bool remove)
{
    if (!req->ifa_index || req->ifa_prefixlen>32) return -LINUX_EINVAL;
    struct net_interface *iface=net_interface_get(ns, req->ifa_index);
    if (!iface) return req->ifa_index==NET_IF_LOOPBACK ? -LINUX_EOPNOTSUPP : -LINUX_ENODEV;
    const struct rtattr *a[9]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(*req),
                          h->nlmsg_len-sizeof(*h)-sizeof(*req),a,9);
    if (rc) return rc;
    for (unsigned i=0;i<9;++i)
        if (a[i] && i!=IFA_LOCAL && i!=IFA_ADDRESS && i!=IFA_FLAGS &&
            i!=IFA_BROADCAST && i!=IFA_LABEL && i!=IFA_CACHEINFO) return -LINUX_EOPNOTSUPP;
    if (!a[IFA_LOCAL] && !a[IFA_ADDRESS]) return -LINUX_EINVAL;
    uint32_t ip=0, peer=0, broadcast=0, flags=req->ifa_flags;
    rc=nl_copy_attr(a[IFA_LOCAL] ? a[IFA_LOCAL] : a[IFA_ADDRESS],&ip,4); if (rc) return rc;
    if (a[IFA_LOCAL] && a[IFA_ADDRESS]) {
        rc=nl_copy_attr(a[IFA_ADDRESS],&peer,4); if (rc) return rc;
        if (peer!=ip) return -LINUX_EOPNOTSUPP;
    }
    if (a[IFA_FLAGS]) { rc=nl_copy_attr(a[IFA_FLAGS],&flags,4); if (rc) return rc; }
    if (flags & ~IFA_F_PERMANENT) return -LINUX_EOPNOTSUPP;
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
        if (cache.ifa_prefered!=UINT32_MAX || cache.ifa_valid!=UINT32_MAX) return -LINUX_EOPNOTSUPP;
    }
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
    if (iface->config.local_ip && !(h->nlmsg_flags & NLM_F_REPLACE)) return -LINUX_EEXIST;
    if (!iface->config.local_ip && (h->nlmsg_flags & NLM_F_REPLACE) &&
        !(h->nlmsg_flags & NLM_F_CREATE)) return -LINUX_EADDRNOTAVAIL;
    return net_interface_configure_ipv4(ns, req->ifa_index,ip,mask,broadcast);
}

/** @brief Dispatch an authorized IPv4 or IPv6 address request to its network.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param h Checked request. @param remove True for delete. @return Zero or errno. */
static int nl_change_address(struct net_namespace *ns, const struct nlmsghdr *h, bool remove)
{
    if (h->nlmsg_len < sizeof(*h)+sizeof(struct ifaddrmsg)) return -LINUX_EINVAL;
    struct ifaddrmsg req; __builtin_memcpy(&req,h+1,sizeof(req));
    if (req.ifa_family == AF_INET) return nl_change_address4(ns, h,&req,remove);
    if (req.ifa_family != AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (!req.ifa_index || req.ifa_prefixlen > 128) return -LINUX_EINVAL;
    const struct rtattr *a[9]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(req),
                          h->nlmsg_len-sizeof(*h)-sizeof(req),a,9); if (rc) return rc;
    for (unsigned i=0;i<9;++i)
        if (a[i] && i!=IFA_LOCAL && i!=IFA_ADDRESS && i!=IFA_FLAGS && i!=IFA_CACHEINFO && i!=IFA_LABEL)
            return -LINUX_EOPNOTSUPP;
    if (!a[IFA_LOCAL] && !a[IFA_ADDRESS]) return -LINUX_EINVAL;
    struct net_ipv6_address entry={.ifindex=req.ifa_index,.prefix_length=req.ifa_prefixlen,
        .scope=req.ifa_scope,.flags=req.ifa_flags,.preferred_until=UINT64_MAX,.valid_until=UINT64_MAX};
    rc=nl_copy_attr(a[IFA_LOCAL] ? a[IFA_LOCAL] : a[IFA_ADDRESS],&entry.address,16); if (rc) return rc;
    if (a[IFA_LOCAL] && a[IFA_ADDRESS]) {
        struct in6_addr peer; rc=nl_copy_attr(a[IFA_ADDRESS],&peer,16); if (rc) return rc;
        if (__builtin_memcmp(&entry.address,&peer,16)) return -LINUX_EOPNOTSUPP;
    }
    if (a[IFA_FLAGS]) { rc=nl_copy_attr(a[IFA_FLAGS],&entry.flags,4); if (rc) return rc; }
    if (entry.flags & ~(NET_IPV6_ADDR_NODAD|NET_IPV6_ADDR_PERMANENT)) return -LINUX_EOPNOTSUPP;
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
    if (entry.valid_until==UINT64_MAX) entry.flags|=NET_IPV6_ADDR_PERMANENT;
    struct net_ipv6_address *existing; uint32_t count;
    rc=nl_addresses(ns, &existing,&count); if (rc) return rc;
    bool found=false;
    for (uint32_t i=0;i<count;++i)
        if (existing[i].ifindex==entry.ifindex && !__builtin_memcmp(&existing[i].address,&entry.address,16))
            { found=true; break; }
    kernel_free(existing);
    if (!remove && found && (h->nlmsg_flags & NLM_F_EXCL)) return -LINUX_EEXIST;
    if (!remove && !found && (h->nlmsg_flags & NLM_F_REPLACE) && !(h->nlmsg_flags & NLM_F_CREATE))
        return -LINUX_EADDRNOTAVAIL;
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
static int nl_change_route4(struct net_namespace *ns, const struct nlmsghdr *h, const struct rtmsg *req, bool remove)
{
    if (req->rtm_dst_len>32 || req->rtm_src_len || req->rtm_tos || req->rtm_flags ||
        (req->rtm_table && req->rtm_table!=RT_TABLE_MAIN) ||
        (req->rtm_type && req->rtm_type!=RTN_UNICAST)) return -LINUX_EOPNOTSUPP;
    const struct rtattr *a[16]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(*req),
                          h->nlmsg_len-sizeof(*h)-sizeof(*req),a,16);
    if (rc) return rc;
    for (unsigned i=0;i<16;++i)
        if (a[i] && i!=RTA_DST && i!=RTA_GATEWAY && i!=RTA_OIF &&
            i!=RTA_PRIORITY && i!=RTA_TABLE) return -LINUX_EOPNOTSUPP;
    if (req->rtm_dst_len && !a[RTA_DST]) return -LINUX_EINVAL;
    struct net_ipv4_route route={.mask=req->rtm_dst_len ? UINT32_MAX << (32u-req->rtm_dst_len) : 0,
                                  .flags=RTF_UP};
    if ((rc=nl_copy_attr(a[RTA_DST],&route.destination,4)) ||
        (rc=nl_copy_attr(a[RTA_GATEWAY],&route.gateway,4)) ||
        (rc=nl_copy_attr(a[RTA_OIF],&route.ifindex,4)) ||
        (rc=nl_copy_attr(a[RTA_PRIORITY],&route.metric,4))) return rc;
    route.destination=__builtin_bswap32(route.destination) & route.mask;
    route.gateway=__builtin_bswap32(route.gateway);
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
    if (remove && !route.mask && !route.gateway) {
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
                entries[i].ifindex==route.ifindex && entries[i].gateway==route.gateway) { found=true; break; }
        kernel_free(entries); if (!found) return -LINUX_ESRCH;
    }
    rc=net_ipv4_route_update(ns, &route,remove,replace);
    if (!rc) netlink_network_changed(ns);
    return rc;
}

/** @brief Dispatch an authorized IPv4 or IPv6 route request to its network.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param h Checked request. @param remove True for delete. @return Zero or errno. */
static int nl_change_route(struct net_namespace *ns, const struct nlmsghdr *h, bool remove)
{
    if (h->nlmsg_len < sizeof(*h)+sizeof(struct rtmsg)) return -LINUX_EINVAL;
    struct rtmsg req; __builtin_memcpy(&req,h+1,sizeof(req));
    if (req.rtm_family == AF_INET) return nl_change_route4(ns, h,&req,remove);
    if (req.rtm_family != AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (req.rtm_dst_len > 128 || req.rtm_src_len || req.rtm_tos || req.rtm_flags ||
        (req.rtm_table && req.rtm_table!=RT_TABLE_MAIN) ||
        (req.rtm_type && req.rtm_type!=RTN_UNICAST)) return -LINUX_EOPNOTSUPP;
    const struct rtattr *a[16]={0};
    int rc=nl_parse_attrs((const uint8_t *)(h+1)+sizeof(req),
                          h->nlmsg_len-sizeof(*h)-sizeof(req),a,16); if (rc) return rc;
    for (unsigned i=0;i<16;++i)
        if (a[i] && i!=RTA_DST && i!=RTA_GATEWAY && i!=RTA_OIF && i!=RTA_PRIORITY && i!=RTA_TABLE)
            return -LINUX_EOPNOTSUPP;
    struct net_ipv6_route route={.prefix_length=req.rtm_dst_len,.metric=1024,.flags=RTF_UP,.valid_until=UINT64_MAX};
    if (req.rtm_dst_len && !a[RTA_DST]) return -LINUX_EINVAL;
    if ((rc=nl_copy_attr(a[RTA_DST],&route.destination,16)) ||
        (rc=nl_copy_attr(a[RTA_GATEWAY],&route.gateway,16)) ||
        (rc=nl_copy_attr(a[RTA_OIF],&route.ifindex,4)) ||
        (rc=nl_copy_attr(a[RTA_PRIORITY],&route.metric,4))) return rc;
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
            !__builtin_memcmp(&existing[i].gateway,&route.gateway,16)) { found=true; break; }
    kernel_free(existing);
    if (!remove && found && (h->nlmsg_flags & NLM_F_EXCL)) return -LINUX_EEXIST;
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
    struct net_namespace *ns = b->net_ns;
    int rc;
    if (!(h->nlmsg_flags & NLM_F_REQUEST)) rc=-LINUX_EINVAL;
    else if (h->nlmsg_type==RTM_GETLINK || h->nlmsg_type==RTM_GETADDR || h->nlmsg_type==RTM_GETROUTE)
        rc=nl_dump(b,h);
    else if (h->nlmsg_type==RTM_NEWLINK || h->nlmsg_type==RTM_SETLINK ||
             h->nlmsg_type==RTM_NEWADDR || h->nlmsg_type==RTM_DELADDR ||
             h->nlmsg_type==RTM_NEWROUTE || h->nlmsg_type==RTM_DELROUTE) {
        struct task *task=sched_current_task();
        if (!task_ns_capable(task, ns ? ns->user_ns : NULL, CAP_NET_ADMIN)) rc=-LINUX_EPERM;
        else if (h->nlmsg_flags & (NLM_F_ECHO|NLM_F_APPEND)) rc=-LINUX_EOPNOTSUPP;
        else if (h->nlmsg_type==RTM_NEWLINK || h->nlmsg_type==RTM_SETLINK)
            rc=nl_change_link(ns, h);
        else if (h->nlmsg_type==RTM_NEWADDR || h->nlmsg_type==RTM_DELADDR)
            rc=nl_change_address(ns, h,h->nlmsg_type==RTM_DELADDR);
        else rc=nl_change_route(ns, h,h->nlmsg_type==RTM_DELROUTE);
    } else rc=-LINUX_EOPNOTSUPP;
    if (rc) { b->used=original; return nl_error(b,h,rc); }
    bool dump=(h->nlmsg_type==RTM_GETLINK || h->nlmsg_type==RTM_GETADDR || h->nlmsg_type==RTM_GETROUTE) &&
              (h->nlmsg_flags & NLM_F_DUMP)==NLM_F_DUMP;
    if ((h->nlmsg_flags & NLM_F_ACK) && !dump) return nl_error(b,h,0);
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
    struct task *task = sched_current_task();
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
        nl_multicast(sender->net_ns, NETLINK_KOBJECT_UEVENT, dst.nl_groups, payload, length, sender, &credentials);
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
    bool has_dump=false, multipart=false;
    while (length-pos >= sizeof(struct nlmsghdr)) {
        struct nlmsghdr h; __builtin_memcpy(&h,input+pos,sizeof(h));
        if (h.nlmsg_len < sizeof(h) || h.nlmsg_len > length-pos) break;
        uint32_t advance=NLMSG_ALIGN(h.nlmsg_len);
        if (advance > length-pos) advance=length-pos;
        uint32_t error_size=NLMSG_ALIGN(sizeof(struct nlmsghdr)+sizeof(struct nlmsgerr)+
                                         h.nlmsg_len-sizeof(struct nlmsghdr));
        if (error_size > NL_MESSAGE_MAX-maximum_reply) return -LINUX_ENOBUFS;
        maximum_reply+=error_size; ++requests;
        if (h.nlmsg_type==RTM_GETLINK || h.nlmsg_type==RTM_GETADDR || h.nlmsg_type==RTM_GETROUTE) {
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
    uint32_t reserved=NL_MESSAGE_MAX*(multipart ? 2u : 1u);
    if (!nl_queue_room(s, reserved)) return -LINUX_ENOBUFS;
    uint8_t *bytes=kernel_malloc(length);
    if (!bytes) return -LINUX_ENOMEM;
    __builtin_memcpy(bytes,input,length);
    struct netlink_message *message=kernel_malloc(sizeof(*message)+NL_MESSAGE_MAX);
    if (!message) { kernel_free(bytes); return -LINUX_ENOMEM; }
    struct netlink_message *completion=NULL;
    if (multipart) {
        completion=kernel_malloc(sizeof(*completion)+sizeof(struct nlmsghdr)+sizeof(int32_t));
        if (!completion) { kernel_free(message); kernel_free(bytes); return -LINUX_ENOMEM; }
        *completion=(struct netlink_message){0};
    }
    int rc=nl_autobind(s,sched_current_task());
    if (rc) { kernel_free(completion); kernel_free(message); kernel_free(bytes); return rc; }
    /* Reserve both slots before publishing any reply. The small terminator is
     * conservatively charged one full slot, as other queued datagrams are. */
    s->queued_bytes+=reserved;
    struct nl_builder builder={.message=message,.completion=completion,.net_ns=s->net_ns,.port=s->port};
    for (pos=0;pos<valid_length;) {
        const struct nlmsghdr *h=(const void *)(bytes+pos);
        rc=nl_request(&builder,h);
        if (rc) {
            s->queued_bytes-=reserved;
            kernel_free(completion); kernel_free(message); kernel_free(bytes); return rc;
        }
        pos+=NLMSG_ALIGN(h->nlmsg_len);
    }
    kernel_free(bytes);
    *message = (struct netlink_message){.length = builder.used};
    struct netlink_message *replies[2]={message,completion};
    bool published = false;
    for (unsigned i=0;i<2;++i) {
        struct netlink_message *reply=replies[i];
        if (!reply) continue;
        reply->length = socket_filter_run(s->filter, reply->data, reply->length);
        if (!reply->length) {
            s->queued_bytes-=NL_MESSAGE_MAX; kernel_free(reply); continue;
        }
        if (s->tail) s->tail->next=reply; else s->head=reply;
        s->tail=reply;
        published = true;
    }
    if (published) kernel_poll_readiness_notify();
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
        s->head=m->next; if (!s->head) s->tail=NULL;
        s->queued_bytes-=NL_MESSAGE_MAX; kernel_free(m);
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
        (nl_queue_room(s, NL_MESSAGE_MAX) ? events&POLLOUT : 0);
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
    if (s->protocol == NETLINK_ROUTE && s->groups) nl_forget_unsubscribed(s->net_ns);
    while (s->head) { struct netlink_message *m=s->head; s->head=m->next; kernel_free(m); }
    kernel_free(s->filter);
    net_namespace_put(s->net_ns);
    kernel_free(s); file->aux=0;
}

/** @brief Cancel a polling wait; timed waits retain no socket or user pointer.
 * @param file Socket OFD. @param task Task being cancelled. */
void task_netlink_cancel_wait(struct task_file *file,struct task *task)
{ (void)file; (void)task; }

/** @brief Export a native socket address after validating both user outputs.
 * @param task Current task. @param address User destination. @param length User socklen.
 * @param value Native address. @return Zero or negative errno. */
static int nl_export_address(struct task *task,uint64_t address,uint64_t length,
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
static int nl_protocol_option(struct task *task, struct netlink_socket *s, bool setting,
                              uint64_t option, uint64_t address, uint64_t length)
{
    if (setting) {
        if ((int32_t)length < 0) return -LINUX_EINVAL;
        if (option == NETLINK_PKTINFO) {
            int32_t enable = 0;
            if (length >= sizeof(enable)) {
                int rc = socket_user_import(task, address, &enable, sizeof(enable));
                if (rc) return rc;
            }
            s->pktinfo = enable != 0;
            return 0;
        }
        if (option != NETLINK_ADD_MEMBERSHIP && option != NETLINK_DROP_MEMBERSHIP)
            return -LINUX_ENOPROTOOPT;
        if (length < sizeof(uint32_t)) return -LINUX_EINVAL;
        uint32_t group;
        int rc = socket_user_import(task, address, &group, sizeof(group));
        if (rc) return rc;
        if (!group || group > 32) return -LINUX_EINVAL;
        uint32_t mask = 1u << (group - 1);
        if (!(mask & (s->protocol == NETLINK_ROUTE ? NL_SUPPORTED_GROUPS : NL_UEVENT_GROUPS)))
            return -LINUX_EOPNOTSUPP;
        rc = nl_set_groups(s, option == NETLINK_ADD_MEMBERSHIP ? s->groups | mask : s->groups & ~mask);
        if (!rc) s->memberships_initialized = true;
        return rc;
    }
    uint32_t capacity;
    int rc = socket_user_length(task, length, &capacity);
    if (rc) return rc;
    if ((int32_t)capacity < 0) return -LINUX_EINVAL;
    uint32_t value, copied, required;
    if (option == NETLINK_PKTINFO) {
        if (capacity < sizeof(value)) return -LINUX_EINVAL;
        value = s->pktinfo;
        copied = required = sizeof(value);
    } else if (option == NETLINK_LIST_MEMBERSHIPS) {
        value = s->groups;
        required = s->memberships_initialized ? sizeof(value) : 0;
        copied = capacity >= required ? required : 0;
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
 * Published sockets retain their creating namespace after FD allocation succeeds.
 * Filter replacement is published only after the candidate is fully validated. */
int64_t syscall_netlink(uint64_t number,uint64_t a0,uint64_t a1,uint64_t a2,
                        uint64_t a3,uint64_t a4,uint64_t a5)
{
    (void)a5;
    struct task *task=sched_current_task();
    if (!task) return -LINUX_ESRCH;
    if (number==__NR_socket) {
        int type=(int)a1&15;
        if (a0!=AF_NETLINK) return -LINUX_EAFNOSUPPORT;
        if (a1 & ~(uint64_t)(15|SOCK_NONBLOCK|SOCK_CLOEXEC)) return -LINUX_EINVAL;
        if (type!=SOCK_RAW && type!=SOCK_DGRAM) return -LINUX_ESOCKTNOSUPPORT;
        if (a2 != NETLINK_ROUTE && a2 != NETLINK_KOBJECT_UEVENT)
            return -LINUX_EPROTONOSUPPORT;
        struct netlink_socket *s=kernel_malloc(sizeof(*s)); if (!s) return -LINUX_ENOMEM;
        struct task_file *file; int fd=task_allocate_fd(task,0,&file);
        if (fd<0) { kernel_free(s); return fd; }
        *s=(struct netlink_socket){.next=netlink_sockets,.net_ns=net_namespace_get(task->net_ns),
            .type=type,.protocol=(int)a2,.sndbuf=NL_BUFFER_DEFAULT,
            .rcvbuf=NL_BUFFER_DEFAULT}; netlink_sockets=s;
        file->flags=TASK_FILE_FLAG_SOCKET|TASK_FILE_FLAG_SOCKET_INET|RELIEFOS_O_RDWR|
                    ((a1&SOCK_NONBLOCK) ? RELIEFOS_O_NONBLOCK : 0);
        file->fd_flags=(a1&SOCK_CLOEXEC) ? RELIEFOS_FD_CLOEXEC : 0;
        file->kind=TASK_FILE_KIND_NETLINK; file->aux=(uintptr_t)s;
        file->socket_ino=(5ULL<<60)|(++netlink_ino & ((1ULL<<60)-1));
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
            if (a2 != SO_REUSEADDR && a2 != SO_SNDBUF && a2 != SO_RCVBUF &&
                (a2 != SO_PASSCRED || s->protocol != NETLINK_KOBJECT_UEVENT))
                return -LINUX_ENOPROTOOPT;
            if ((int32_t)a4 < (int32_t)sizeof(int32_t))
                return -LINUX_EINVAL;
            int32_t value;
            int ret = socket_user_import(task, a3, &value, sizeof(value));
            if (ret) return ret;
            if (a2 == SO_SNDBUF || a2 == SO_RCVBUF) {
                uint32_t size = (uint32_t)value;
                if (size > NL_BUFFER_REQUEST_MAX) size = NL_BUFFER_REQUEST_MAX;
                size *= 2u;
                uint32_t minimum = a2 == SO_SNDBUF ? NL_SNDBUF_MIN : NL_RCVBUF_MIN;
                if (size < minimum) size = minimum;
                if (a2 == SO_SNDBUF) s->sndbuf = size;
                else s->rcvbuf = size;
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
