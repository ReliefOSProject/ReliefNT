/* IPv4 datagrams share the task_file open-description lifetime. All entry
 * points run under the kernel execution lock, including packet delivery. */
#include <reliefnt/net_udp.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/net.h>
#include <reliefnt/net_device.h>
#include <reliefnt/net_interface.h>
#include <net/net_namespace.h>
#include <net/ip.h>
#include <linux/random.h>
#include <linux/user_namespace.h>
#include <reliefnt/heap.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/socket_usercopy.h>
#include <reliefnt/time.h>
#include <linux/futex.h>
#include <reliefnt/wait.h>
#include <linux/socket.h>
#include <linux/in.h>
#include <linux/errno.h>
#include <linux/capability.h>
#include <linux/poll.h>

#define UDP_QUEUE_LENGTH 16u
#define UDP_MAX_PAYLOAD 1472u
#define UDP6_MAX_PAYLOAD 65527u
#define UDP_SO_BROADCAST 6
#define UDP6_GROUP_LIMIT 16u
#ifndef IPV6_2292HOPLIMIT
#define IPV6_2292HOPLIMIT 8
#endif

struct udp_packet {
    struct udp_packet *next;
    uint32_t source, length;
    struct in6_addr source6, destination6;
    uint32_t ifindex;
    uint8_t hops;
    bool ipv4;
    uint16_t port;
    struct linux_timeval timestamp;
    bool timestamp_valid;
    unsigned char data[];
};
struct udp_error {
    struct udp_error *next;
    struct sockaddr_storage destination;
    struct net_udp_error_info info;
    uint32_t length;
    bool ipv4;
    unsigned char data[];
};
struct udp_socket {
    struct net *net_ns;
    uint32_t local, remote;
    struct in6_addr local6, remote6;
    uint32_t scope6, remote_scope6, multicast_if;
    int unicast_hops, multicast_hops, mtu_discover;
    int ipv4_ttl, ipv4_multicast_ttl, ipv4_mtu_discover;
    int priority;
    uint32_t timestamp_option;
    uint8_t ipv4_tos;
    bool ipv4_pktinfo, ipv4_recvttl, ipv4_multicast_loop, ipv4_multicast_all;
    bool ipv4_freebind;
    bool ipv4_recverr, ipv6_recverr;
    uint32_t ipv4_multicast_if, ipv4_multicast_source;
    uint32_t ipv4_unicast_if, ipv6_unicast_if;
    struct { uint32_t address, ifindex; } groups4[UDP6_GROUP_LIMIT];
    uint32_t uid;
    uint64_t ino;
    uint16_t port, remote_port;
    bool bound, connected, broadcast, reuse, ipv6, v6only, multicast_loop;
    bool recv_pktinfo, recv_hoplimit, recv_old_hoplimit, dont_fragment;
    struct { struct in6_addr address; uint32_t ifindex; bool used; } groups[UDP6_GROUP_LIMIT];
    bool receive_timeout_immediate;
    int ifindex;
    int error;
    uint64_t receive_timeout;
    uint64_t tx_tick;
    uint32_t tx_ifindex;
    uint32_t queued;
    struct udp_packet *head, *tail;
    uint32_t errors_queued;
    struct udp_error *errors_head, *errors_tail;
    struct udp_socket *registry_next;
};
static struct udp_socket *sockets;
static uint64_t proc_udp_ino, loopback_bytes, loopback_packets;
static uint16_t swap16(uint16_t x) { return __builtin_bswap16(x); }
static uint32_t swap32(uint32_t x) { return __builtin_bswap32(x); }

/** @brief Remember a unicast Ethernet send until the next read attempt.
 * @param s Execution-owned UDP socket.
 * @param ifindex Outbound interface, or zero for a non-unicast send.
 */
static void udp_remember_transmit(struct udp_socket *s, uint32_t ifindex)
{
    s->tx_ifindex = !s->net_ns && ifindex > NET_IF_LOOPBACK ? ifindex : 0;
    if (s->tx_ifindex) s->tx_tick = time_ticks();
}

/** @brief Use one short receive recheck following a recent Ethernet send.
 * @param s Execution-owned UDP socket whose normal receive queue was just polled.
 */
static void udp_check_reply(struct udp_socket *s)
{
    uint32_t ifindex = s->tx_ifindex;
    s->tx_ifindex = 0;
    if (ifindex && !s->head && !s->error && time_ticks() - s->tx_tick <= 1)
        net_poll_datagram_reply(ifindex);
}

static struct udp_socket *udp_from_file(struct task_file *file)
{ return file && file->kind == TASK_FILE_KIND_UDP ? (void *)(uintptr_t)file->aux : NULL; }

/** @brief Retain the enabled socket's realtime sample in one owned datagram.
 * @param socket Borrowed UDP endpoint under execution ownership.
 * @param packet Owned queued or newly allocated datagram.
 * Lazy sampling covers enabling timestamps after arrival and keeps PEEK stable.
 */
static void udp_timestamp(const struct udp_socket *socket, struct udp_packet *packet)
{
    if (!socket->timestamp_option || packet->timestamp_valid) return;
    struct linux_timespec now;
    if (time_clock_get(LINUX_CLOCK_REALTIME, &now)) return;
    packet->timestamp = (struct linux_timeval){now.tv_sec, now.tv_nsec / 1000};
    packet->timestamp_valid = true;
}

/** @brief Test a host-order IPv4 destination for the multicast prefix.
 * @param address IPv4 address. @return True within 224.0.0.0/4. */
static bool udp4_multicast(uint32_t address)
{
    return (address & 0xf0000000u) == 0xe0000000u;
}

/** @brief Match one socket's IPv4 group membership on the ingress link.
 * @param s Borrowed socket. @param address Multicast destination.
 * @param ifindex Ingress interface. @return True for a retained subscription. */
static bool udp4_group_member(const struct udp_socket *s, uint32_t address, uint32_t ifindex)
{
    for (unsigned i = 0; i < UDP6_GROUP_LIMIT; ++i)
        if (s->groups4[i].address == address && s->groups4[i].ifindex == ifindex)
            return true;
    return false;
}

/** @brief Apply per-socket or creating-network-wide IPv4 multicast membership.
 * @param s Receiving endpoint. @param address Multicast destination.
 * @param ifindex Ingress link. @return True when delivery is subscribed. */
static bool udp4_group_accepts(const struct udp_socket *s, uint32_t address, uint32_t ifindex)
{
    if (udp4_group_member(s, address, ifindex)) return true;
    if (!s->ipv4_multicast_all) return false;
    for (const struct udp_socket *other = sockets; other; other = other->registry_next)
        if (other->net_ns == s->net_ns && udp4_group_member(other, address, ifindex))
            return true;
    return false;
}

/** @copydoc task_udp_namespace */
struct net *task_udp_namespace(const struct task_file *file)
{
    const struct udp_socket *s = udp_from_file((struct task_file *)file);
    return s ? s->net_ns : NULL;
}

/** @brief Test whether an IPv6 address is unspecified.
 * @param address Network-order address. @return True for the all-zero address. */
static bool udp6_any(const struct in6_addr *address)
{
    static const struct in6_addr zero = {0};
    return !__builtin_memcmp(address, &zero, sizeof(zero));
}

/** @brief Test whether an IPv6 address encodes an IPv4-mapped endpoint.
 * @param address Network-order address. @return True for ::ffff:0:0/96. */
static bool udp6_mapped(const struct in6_addr *address)
{
    static const uint8_t prefix[12] = {0,0,0,0,0,0,0,0,0,0,255,255};
    return !__builtin_memcmp(address->s6_addr, prefix, sizeof(prefix));
}

/** @brief Extract the host-order IPv4 value from a mapped address.
 * @param address IPv4-mapped address. @return Host-order IPv4 value. */
static uint32_t udp6_unmap(const struct in6_addr *address)
{
    const uint8_t *a = address->s6_addr + 12;
    return ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) | ((uint32_t)a[2] << 8) | a[3];
}

/** @brief Form a network-order mapped IPv6 address from IPv4.
 * @param ip Host-order IPv4 value. @return IPv4-mapped address. */
static struct in6_addr udp6_map(uint32_t ip)
{
    struct in6_addr address = {0};
    address.s6_addr[10] = address.s6_addr[11] = 255;
    address.s6_addr[12] = (uint8_t)(ip >> 24);
    address.s6_addr[13] = (uint8_t)(ip >> 16);
    address.s6_addr[14] = (uint8_t)(ip >> 8);
    address.s6_addr[15] = (uint8_t)ip;
    return address;
}

/** @brief Read a network-order 16-bit field without alignment requirements.
 * @param bytes Two readable bytes. @return Host-order value. */
static uint16_t udp_read_u16(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] << 8) | bytes[1];
}

/** @brief Read a network-order IPv4 field without alignment requirements.
 * @param bytes Four readable bytes. @return Host-order address. */
static uint32_t udp_read_u32(const uint8_t *bytes)
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | bytes[3];
}

/** @brief Release all independently owned extended errors for one endpoint.
 * @param s Execution-owned socket. The ordinary data queue and pending errno survive. */
static void udp_errors_clear(struct udp_socket *s)
{
    while (s->errors_head) {
        struct udp_error *error = s->errors_head;
        s->errors_head = error->next;
        kernel_free(error);
    }
    s->errors_tail = NULL;
    s->errors_queued = 0;
}

/** @copydoc net_udp_error_input */
void net_udp_error_input(struct net *ns, uint32_t ifindex,
                          const uint8_t *packet, uint32_t length,
                          const struct sock_extended_err *error,
                          const struct sockaddr_storage *offender)
{
    if (!packet || !error || !error->ee_errno || length < 28) return;
    bool ipv4 = packet[0] >> 4 == 4;
    uint32_t header, total;
    struct in6_addr source6, destination6;
    uint32_t source4 = 0, destination4 = 0;
    if (ipv4) {
        header = (packet[0] & 15u) * 4u;
        total = udp_read_u16(packet + 2);
        if (header < 20 || length < header + 8 || total < header + 8 ||
            packet[9] != 17 || (udp_read_u16(packet + 6) & 0x1fffu)) return;
        source4 = udp_read_u32(packet + 12);
        destination4 = udp_read_u32(packet + 16);
        source6 = udp6_map(source4);
        destination6 = udp6_map(destination4);
    } else {
        if (packet[0] >> 4 != 6 || length < 48 || packet[6] != 17) return;
        header = 40;
        total = 40u + udp_read_u16(packet + 4);
        if (total < 48) return;
        __builtin_memcpy(&source6, packet + 8, sizeof(source6));
        __builtin_memcpy(&destination6, packet + 24, sizeof(destination6));
    }
    uint32_t udp_length = udp_read_u16(packet + header + 4);
    if (udp_length < 8 || udp_length > total - header) return;
    if (length > header + udp_length) length = header + udp_length;
    uint16_t source_port = udp_read_u16(packet + header);
    uint16_t destination_port = udp_read_u16(packet + header + 2);
    for (struct udp_socket *s = sockets; s; s = s->registry_next) {
        if (s->net_ns != ns || !s->bound || s->port != source_port ||
            (s->ifindex && ifindex && (uint32_t)s->ifindex != ifindex)) continue;
        bool recverr = ipv4 ? s->ipv4_recverr : s->ipv6_recverr;
        if (ipv4) {
            if ((s->ipv6 && (s->v6only || (!udp6_any(&s->local6) && !udp6_mapped(&s->local6)))) ||
                (s->local && s->local != source4) ||
                (s->connected && (s->remote != destination4 || s->remote_port != destination_port)) ||
                (!recverr && !s->connected)) continue;
        } else if (!s->ipv6 ||
            (ifindex && ((s->scope6 && s->scope6 != ifindex) ||
                         (s->remote_scope6 && s->remote_scope6 != ifindex))) ||
            (!udp6_any(&s->local6) && __builtin_memcmp(&s->local6, &source6, sizeof(source6))) ||
            (s->connected && (s->remote_port != destination_port ||
                __builtin_memcmp(&s->remote6, &destination6, sizeof(destination6))))) continue;
        s->error = (int)error->ee_errno;
        kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_UDP,
                                        (uintptr_t)s, POLLERR);
        if (!recverr || s->errors_queued == UDP_QUEUE_LENGTH) continue;
        uint32_t payload_length = length - header - 8;
        struct udp_error *record = kernel_malloc(sizeof(*record) + payload_length);
        if (!record) continue;
        *record = (struct udp_error){.info.error = *error,
            .length = payload_length, .ipv4 = !s->ipv6};
        if (offender) record->info.offender = *offender;
        if (s->ipv6 && offender && offender->ss_family == AF_INET) {
            const struct sockaddr_in *from = (const void *)offender;
            struct sockaddr_in6 from6 = {.sin6_family = AF_INET6,
                .sin6_addr = udp6_map(swap32(from->sin_addr.s_addr))};
            __builtin_memset(&record->info.offender, 0, sizeof(record->info.offender));
            __builtin_memcpy(&record->info.offender, &from6, sizeof(from6));
        }
        if (s->ipv6) {
            struct sockaddr_in6 to = {.sin6_family = AF_INET6,
                .sin6_addr = destination6, .sin6_port = swap16(destination_port),
                .sin6_scope_id = !ipv4 && destination6.s6_addr[0] == 0xfe &&
                    (destination6.s6_addr[1] & 0xc0) == 0x80 ? ifindex : 0};
            __builtin_memcpy(&record->destination, &to, sizeof(to));
        } else {
            struct sockaddr_in to = {.sin_family = AF_INET,
                .sin_addr.s_addr = swap32(destination4), .sin_port = swap16(destination_port)};
            __builtin_memcpy(&record->destination, &to, sizeof(to));
        }
        if (payload_length) __builtin_memcpy(record->data, packet + header + 8, payload_length);
        if (s->errors_tail) s->errors_tail->next = record;
        else s->errors_head = record;
        s->errors_tail = record;
        ++s->errors_queued;
    }
    kernel_poll_readiness_notify();
}

/** @brief Check whether two bound sockets overlap in the IPv4 namespace.
 * @param s First socket. @param ip First socket's requested IPv4 address.
 * @param other Existing socket. @return True when both can receive the same IPv4 tuple. */
static bool udp_ipv4_overlap(const struct udp_socket *s, uint32_t ip,
                             const struct udp_socket *other)
{
    if (s->ipv6 && (s->v6only || (!udp6_any(&s->local6) && !udp6_mapped(&s->local6)))) return false;
    if (other->ipv6 && (other->v6only || (!udp6_any(&other->local6) && !udp6_mapped(&other->local6)))) return false;
    return !ip || !other->local || ip == other->local;
}

/**
 * @brief Bind a UDP socket to an address and check registered port conflicts.
 * @param s Socket to bind.
 * @param ip Requested local IPv4 address, or zero for any address.
 * @param port Requested local port, or zero for automatic allocation.
 * @return Zero on success or a negative errno.
 * IP_FREEBIND admits non-local IPv4 addresses within the creating network.
 * Binding a privileged port requires CAP_NET_BIND_SERVICE in the network owner.
 * Port conflicts and interface overlap are checked after address admission.
 */
static int bind_port(struct udp_socket *s, uint32_t ip, uint16_t port)
{
    if (s->bound) return -LINUX_EINVAL;
    if (ip && !udp4_multicast(ip) && !s->ipv4_freebind &&
        !READ_ONCE((s->net_ns ? s->net_ns : &init_net)->ipv4.sysctl_ip_nonlocal_bind) &&
        !net_interface_for_ipv4(s->net_ns, ip)) return -LINUX_EADDRNOTAVAIL;
    struct task_struct *task = sched_current_task();
    struct net *net = s->net_ns ? s->net_ns : &init_net;
    if (port && inet_port_requires_bind_service(net, port) &&
        !task_ns_capable(task, s->net_ns ? s->net_ns->user_ns : NULL, CAP_NET_BIND_SERVICE))
        return -LINUX_EACCES;
    int low, high;
    inet_get_local_port_range(net, &low, &high);
    unsigned int count = port ? 1U : (unsigned int)(high - low + 1);
    unsigned int start = port ? 0 : get_random_u32_below(count);
    for (unsigned int attempt = 0; attempt < count; ++attempt) {
        uint16_t candidate = port ? port : low + (start + attempt) % count;
        if (!port && inet_is_local_reserved_port(net, candidate)) continue;
        bool conflict = false;
        for (struct udp_socket *other = sockets; other;
             other = other->registry_next) {
            if (other == s || other->net_ns != s->net_ns || !other->bound || other->port != candidate ||
                (s->reuse && other->reuse) ||
                (s->ifindex && other->ifindex && s->ifindex != other->ifindex)) continue;
            if (udp_ipv4_overlap(s, ip, other)) conflict = true;
            if (s->ipv6 && other->ipv6 && !udp6_mapped(&s->local6) &&
                !udp6_mapped(&other->local6) &&
                (udp6_any(&s->local6) || udp6_any(&other->local6) ||
                 !__builtin_memcmp(&s->local6, &other->local6, sizeof(s->local6))) &&
                (!s->scope6 || !other->scope6 || s->scope6 == other->scope6))
                conflict = true;
        }
        if (!conflict) { s->local = ip; s->port = candidate; s->bound = true; return 0; }
        if (port) return -LINUX_EADDRINUSE;
    }
    return -LINUX_EADDRINUSE;
}

/**
 * @brief Queue one received IPv4 datagram for each matching UDP endpoint.
 * @param ns Borrowed ingress network, NULL for the initial network.
 * @param source Source IPv4 address.
 * @param destination Destination IPv4 address.
 * @param source_port Source transport port.
 * @param destination_port Destination local port.
 * @param data Datagram payload.
 * @param length Payload bytes.
 * @param ifindex Incoming interface index.
 * @param ttl Received IPv4 time to live.
 */
void net_udp_input_ex(struct net *ns, uint32_t source, uint32_t destination, uint16_t source_port,
                       uint16_t destination_port, const void *data, uint32_t length, int ifindex, uint8_t ttl)
{
    if (length > UDP_MAX_PAYLOAD) return;
    bool multicast = udp4_multicast(destination);
    for (struct udp_socket *s = sockets; s; s = s->registry_next) {
        if (s->net_ns != ns) continue;
        if (s->ipv6 && (s->v6only ||
            (!udp6_any(&s->local6) && !udp6_mapped(&s->local6)) ||
            (s->connected && !udp6_mapped(&s->remote6)))) continue;
        if (!s->bound || (s->ifindex && s->ifindex != ifindex) || s->port != destination_port ||
            (s->local && s->local != destination) ||
            (s->connected && (s->remote != source || s->remote_port != source_port)) ||
            s->queued >= UDP_QUEUE_LENGTH) continue;
        if (multicast && !udp4_group_accepts(s, destination, (uint32_t)ifindex)) continue;
        struct udp_packet *packet = kernel_malloc(sizeof(*packet) + length);
        if (!packet) continue;
        *packet = (struct udp_packet){.source = source, .port = source_port, .length = length,
            .source6 = udp6_map(source), .destination6 = udp6_map(destination),
            .ifindex = (uint32_t)ifindex, .hops = ttl, .ipv4 = true};
        udp_timestamp(s, packet);
        __builtin_memcpy(packet->data, data, length);
        if (s->tail) s->tail->next = packet;
        else s->head = packet;
        s->tail = packet;
        ++s->queued;
        kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_UDP,
                                        (uintptr_t)s, POLLIN);
        kernel_poll_readiness_notify();
        if (destination != 0xffffffffu && !multicast) break;
    }
}

/** @copydoc net_udp_input */
void net_udp_input(struct net *ns, uint32_t source, uint32_t destination,
                    uint16_t source_port, uint16_t destination_port, const void *data,
                    uint32_t length, int ifindex)
{
    net_udp_input_ex(ns, source, destination, source_port, destination_port, data, length, ifindex, 64);
}

/** @brief Queue a validated native IPv6 UDP datagram for a matching endpoint.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param source Network-order source. @param destination Network-order destination.
 * @param source_port Host-order source port. @param destination_port Host-order local port.
 * @param data Borrowed datagram bytes. @param length Byte count. @param ifindex Ingress interface.
 * @param hops Received hop limit. @return True if at least one socket accepted the datagram. */
bool net_udp6_input(struct net *ns, const struct in6_addr *source, const struct in6_addr *destination,
                    uint16_t source_port, uint16_t destination_port, const void *data,
                    uint32_t length, uint32_t ifindex, uint8_t hops)
{
    if (length > UDP6_MAX_PAYLOAD) return false;
    bool delivered = false;
    for (struct udp_socket *s = sockets; s; s = s->registry_next) {
        if (s->net_ns != ns || !s->ipv6 || !s->bound || s->port != destination_port ||
            (s->ifindex && (uint32_t)s->ifindex != ifindex) ||
            (s->scope6 && s->scope6 != ifindex) ||
            (!udp6_any(&s->local6) && __builtin_memcmp(&s->local6, destination, sizeof(*destination))) ||
            (s->connected && (s->remote_port != source_port ||
                __builtin_memcmp(&s->remote6, source, sizeof(*source)))) ||
            s->queued >= UDP_QUEUE_LENGTH) continue;
        if (destination->s6_addr[0] == 0xff) {
            bool joined = false;
            for (unsigned i = 0; i < UDP6_GROUP_LIMIT; ++i)
                if (s->groups[i].used && s->groups[i].ifindex == ifindex &&
                    !__builtin_memcmp(&s->groups[i].address, destination, sizeof(*destination))) joined = true;
            if (!joined) continue;
        }
        struct udp_packet *packet = kernel_malloc(sizeof(*packet) + length);
        if (!packet) continue;
        *packet = (struct udp_packet){.source6 = *source, .destination6 = *destination,
            .port = source_port, .length = length, .ifindex = ifindex, .hops = hops};
        udp_timestamp(s, packet);
        if (length) __builtin_memcpy(packet->data, data, length);
        if (s->tail) s->tail->next = packet;
        else s->head = packet;
        s->tail = packet;
        ++s->queued;
        kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_UDP,
                                        (uintptr_t)s, POLLIN);
        kernel_poll_readiness_notify();
        delivered = true;
        if (destination->s6_addr[0] != 0xff) break;
    }
    return delivered;
}

static int import_address(uint64_t pointer, uint32_t length, struct sockaddr_in *out)
{
    if ((int32_t)length < 0 || length < sizeof(*out)) return -LINUX_EINVAL;
    int prep=socket_user_prepare(sched_current_task(),pointer,sizeof(*out),false);
    if(prep)return prep;
    if (!user_range_ok(pointer, sizeof(*out))) return -LINUX_EFAULT;
    __builtin_memcpy(out, (void *)(uintptr_t)pointer, sizeof(*out));
    return out->sin_family == AF_INET ? 0 : -LINUX_EAFNOSUPPORT;
}

static int export_address(uint64_t pointer, uint64_t length_pointer, uint32_t ip, uint16_t port)
{
    uint32_t length;int prep=socket_user_length(sched_current_task(),length_pointer,&length);
    if(prep)return prep;
    if ((int32_t)length < 0) return -LINUX_EINVAL;
    if (length > sizeof(struct sockaddr_in)) length = sizeof(struct sockaddr_in);
    prep=socket_user_prepare(sched_current_task(),pointer,length,true);if(prep)return prep;
    if (length && !user_range_writable(pointer, length)) return -LINUX_EFAULT;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = swap16(port),
                                  .sin_addr = {.s_addr = swap32(ip)}};
    __builtin_memcpy((void *)(uintptr_t)pointer, &address, length);
    *(uint32_t *)(uintptr_t)length_pointer = sizeof(address);
    return 0;
}

/** @brief Import the complete Linux IPv6 socket address before changing state.
 * @param pointer User address. @param length Available bytes. @param out Kernel copy.
 * @return Zero or negative EINVAL/EFAULT/EAFNOSUPPORT. */
static int udp6_import(uint64_t pointer, uint32_t length, struct sockaddr_in6 *out)
{
    if ((int32_t)length < 0 || length < sizeof(*out)) return -LINUX_EINVAL;
    int ret = socket_user_prepare(sched_current_task(), pointer, sizeof(*out), false);
    if (ret) return ret;
    if (!user_range_ok(pointer, sizeof(*out))) return -LINUX_EFAULT;
    __builtin_memcpy(out, (void *)(uintptr_t)pointer, sizeof(*out));
    return out->sin6_family == AF_INET6 ? 0 : -LINUX_EAFNOSUPPORT;
}

/** @brief Copy an IPv6 socket address and its actual size to checked user memory.
 * @param pointer User output. @param length_pointer User socklen_t. @param address Value to export.
 * @return Zero or a negative errno without changing socket state. */
static int udp6_export(uint64_t pointer, uint64_t length_pointer, const struct sockaddr_in6 *address)
{
    uint32_t length;
    int ret = socket_user_length(sched_current_task(), length_pointer, &length);
    if (ret) return ret;
    if ((int32_t)length < 0) return -LINUX_EINVAL;
    if (length > sizeof(*address)) length = sizeof(*address);
    ret = socket_user_prepare(sched_current_task(), pointer, length, true);
    if (ret) return ret;
    if (length && !user_range_writable(pointer, length)) return -LINUX_EFAULT;
    if (length) __builtin_memcpy((void *)(uintptr_t)pointer, address, length);
    *(uint32_t *)(uintptr_t)length_pointer = sizeof(*address);
    return 0;
}

/** @brief Observe or consume an extended error independently of normal datagrams.
 * @param s Execution-owned UDP socket. @param data Prepared output bytes.
 * @param length Payload capacity. @param flags Receive flags, with internal PEEK support.
 * @param address Optional prepared user destination. @param address_length User socklen.
 * @param source Optional kernel destination sockaddr. @param source_length Native size output.
 * @param info Optional owned metadata output. @return Bytes or EAGAIN, with no waiting.
 * Final dequeue regenerates the pending errno from the next retained error.
 */
static int udp_error_recv(struct udp_socket *s, void *data, uint32_t length, uint32_t flags,
                          uint64_t address, uint64_t address_length,
                          void *source, uint32_t *source_length, struct net_udp_rx_info *info)
{
    net_poll_packets();
    struct udp_error *error = s->errors_head;
    if (!error) return -LINUX_EAGAIN;
    uint32_t native_size = s->ipv6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    if (address) {
        int result;
        if (s->ipv6) result = udp6_export(address, address_length, (void *)&error->destination);
        else {
            const struct sockaddr_in *to = (const void *)&error->destination;
            result = export_address(address, address_length, swap32(to->sin_addr.s_addr), swap16(to->sin_port));
        }
        if (result) return result;
    }
    if (source && source_length) {
        __builtin_memcpy(source, &error->destination, native_size);
        *source_length = native_size;
    }
    if (info) *info = (struct net_udp_rx_info){.ipv4 = error->ipv4,
        .error_queue = true, .extended = error->info};
    uint32_t copied = length < error->length ? length : error->length;
    if (copied) __builtin_memcpy(data, error->data, copied);
    int result = (flags & MSG_TRUNC) ? (int)error->length : (int)copied;
    if (!(flags & MSG_PEEK)) {
        s->errors_head = error->next;
        if (!s->errors_head) s->errors_tail = NULL;
        --s->errors_queued;
        s->error = s->errors_head ? (int)s->errors_head->info.error.ee_errno : 0;
        kernel_free(error);
    }
    return result;
}

/** @brief Bind an IPv6 UDP socket with shared IPv4 port conflict checks.
 * @param s Unbound socket. @param address Checked native socket address.
 * @return Zero or negative errno; failed attempts do not alter the binding. */
static int udp6_bind(struct udp_socket *s, const struct sockaddr_in6 *address)
{
    if (s->bound) return -LINUX_EINVAL;
    const struct in6_addr *ip = &address->sin6_addr;
    uint32_t scope = net_ipv6_needs_scope_id(ip) ? address->sin6_scope_id : 0;
    if (udp6_mapped(ip) && s->v6only) return -LINUX_EINVAL;
    if (scope && !net_interface_exists(s->net_ns, scope)) return -LINUX_ENODEV;
    if (scope && s->ifindex && scope != (uint32_t)s->ifindex)
        return -LINUX_EINVAL;
    if (ip->s6_addr[0] == 0xfe && (ip->s6_addr[1] & 0xc0) == 0x80 && !scope)
        return -LINUX_EINVAL;
    if (!udp6_any(ip) && !udp6_mapped(ip) && ip->s6_addr[0] != 0xff) {
        struct net_ipv6_address entries[32];
        uint32_t count = net_ipv6_addresses(s->net_ns, entries, 32);
        bool found = false;
        for (uint32_t i = 0; i < count && i < 32; ++i)
            if (!__builtin_memcmp(&entries[i].address, ip, sizeof(*ip)) &&
                !(entries[i].flags & (NET_IPV6_ADDR_TENTATIVE | NET_IPV6_ADDR_DADFAILED)) &&
                (!scope || entries[i].ifindex == scope)) found = true;
        if (!found) return -LINUX_EADDRNOTAVAIL;
    }
    s->local6 = *ip;
    s->scope6 = scope;
    int ret = bind_port(s, udp6_mapped(ip) ? udp6_unmap(ip) : 0, swap16(address->sin6_port));
    if (ret < 0) { s->local6 = (struct in6_addr){0}; s->scope6 = 0; }
    return ret;
}

/** @brief Send IPv4 UDP through the socket's retained network and route.
 * @param s Owning socket. @param ip Host-order destination. @param port Peer port.
 * @param data Borrowed payload. @param length Payload bytes.
 * @param info Optional checked per-message routing and TTL hints.
 * @return Accepted bytes or negative errno. Local delivery requires a ready
 * interface and accounts traffic in the creating network under execution ownership.
 * Hardware output carries the socket's complete IPv4 TOS byte. Per-message
 * and bound-device selection precede the unicast or multicast output default.
 */
static int udp4_send(struct udp_socket *s, uint32_t ip, uint16_t port,
                     const void *data, uint32_t length, const struct net_udp_tx_info *info)
{
    if (!port) return -LINUX_EINVAL;
    if (ip == UINT32_MAX && !s->broadcast) return -LINUX_EACCES;
    bool multicast = udp4_multicast(ip);
    uint32_t scope = info && info->ifindex ? info->ifindex : (uint32_t)s->ifindex;
    if (!scope) scope = multicast ? s->ipv4_multicast_if : s->ipv4_unicast_if;
    if (s->ifindex && scope != (uint32_t)s->ifindex) return -LINUX_EINVAL;
    uint32_t source = info && info->source4 ? info->source4 : s->local;
    if (udp4_multicast(source)) source = 0;
    if (!source && multicast) source = s->ipv4_multicast_source;
    int ttl = info && info->ttl >= 0 ? info->ttl :
        multicast ? s->ipv4_multicast_ttl : s->ipv4_ttl;
    if (!s->bound) {
        int ret = bind_port(s, 0, 0);
        if (ret < 0) return ret;
    }
    struct net_ipv4_path path;
    int ret = net_ipv4_route_lookup(s->net_ns, ip, source, scope, &path);
    if (ret < 0) return ret;
    if (net_interface_for_ipv4(s->net_ns, ip)) {
        if (!net_interface_is_ready(s->net_ns, path.ifindex)) return -LINUX_ENETDOWN;
        if (s->net_ns) {
            s->net_ns->udp_loopback_bytes += length + 28;
            ++s->net_ns->udp_loopback_packets;
        } else {
            loopback_bytes += length + 28;
            ++loopback_packets;
        }
        net_udp_input_ex(s->net_ns, path.source, ip, s->port, port, data, length,
                           (int)path.ifindex, (uint8_t)ttl);
        udp_remember_transmit(s, 0);
        return (int)length;
    }
    if (multicast && (!ttl || path.ifindex == NET_IF_LOOPBACK)) ret = 0;
    else ret = net_ipv4_send_udp_options_tos(s->net_ns, path.ifindex, path.source, ip,
                                    s->port, port, data, length, (uint8_t)ttl,
                                    s->ipv4_mtu_discover == IP_PMTUDISC_DO ||
                                    s->ipv4_mtu_discover == IP_PMTUDISC_PROBE, s->ipv4_tos);
    if (ret >= 0 && multicast && s->ipv4_multicast_loop)
        net_udp_input_ex(s->net_ns, path.source, ip, s->port, port, data, length,
                           (int)path.ifindex, (uint8_t)ttl);
    if (ret >= 0) udp_remember_transmit(s, !multicast && ip != UINT32_MAX ? path.ifindex : 0);
    return ret < 0 ? ret : (int)length;
}

/** @brief Send native or mapped IPv6 UDP within the socket's creating network.
 * @param s Owning socket. @param data Borrowed payload. @param length Payload bytes.
 * @param address Optional user destination. @param address_length Destination bytes.
 * @param info Optional checked per-message routing and hop-limit hints.
 * @return Accepted payload bytes or a negative errno. Unicast output uses its
 * own interface default after explicit scope, message and bound-device hints. */
static int udp6_send(struct udp_socket *s, const void *data, uint32_t length,
                     uint64_t address, uint32_t address_length, const struct net_udp_tx_info *info)
{
    struct sockaddr_in6 to = {.sin6_family = AF_INET6, .sin6_addr = s->remote6,
        .sin6_port = swap16(s->remote_port), .sin6_scope_id = s->remote_scope6};
    if (address) { int ret = udp6_import(address, address_length, &to); if (ret) return ret; }
    else if (!s->connected) return -LINUX_EDESTADDRREQ;
    uint16_t port = swap16(to.sin6_port);
    if (!port) return -LINUX_EINVAL;
    if (udp6_mapped(&to.sin6_addr)) {
        if (length > UDP_MAX_PAYLOAD) return -LINUX_EMSGSIZE;
        if (s->v6only || (!udp6_any(&s->local6) && !udp6_mapped(&s->local6))) return -LINUX_ENETUNREACH;
        struct net_udp_tx_info mapped = info ? *info : (struct net_udp_tx_info){.ttl = -1, .hops = -1};
        if (!udp6_any(&mapped.source6)) {
            if (!udp6_mapped(&mapped.source6)) return -LINUX_EINVAL;
            mapped.source4 = udp6_unmap(&mapped.source6);
        }
        return udp4_send(s, udp6_unmap(&to.sin6_addr), port, data, length, &mapped);
    }
    if (udp6_mapped(&s->local6)) return -LINUX_ENETUNREACH;
    if (to.sin6_scope_id && s->ifindex && to.sin6_scope_id != (uint32_t)s->ifindex)
        return -LINUX_EINVAL;
    uint32_t scope = to.sin6_scope_id ? to.sin6_scope_id : (uint32_t)s->ifindex;
    if (info && info->ifindex) {
        if ((s->ifindex && info->ifindex != (uint32_t)s->ifindex) ||
            (to.sin6_scope_id && info->ifindex != to.sin6_scope_id)) return -LINUX_EINVAL;
        scope = info->ifindex;
    }
    if (!scope) scope = to.sin6_addr.s6_addr[0] == 0xff ?
        s->multicast_if : s->ipv6_unicast_if;
    const struct in6_addr *source = info && !udp6_any(&info->source6) ? &info->source6 : &s->local6;
    struct net_ipv6_path path;
    int ret = net_ipv6_route(s->net_ns, &to.sin6_addr, scope, source, &path);
    if (ret < 0) return ret;
    if (!s->bound) { ret = bind_port(s, 0, 0); if (ret < 0) return ret; }
    uint8_t *packet = kernel_malloc(length + 8);
    if (!packet) return -LINUX_ENOMEM;
    packet[0] = (uint8_t)(s->port >> 8); packet[1] = (uint8_t)s->port;
    packet[2] = (uint8_t)(port >> 8); packet[3] = (uint8_t)port;
    packet[4] = (uint8_t)((length + 8) >> 8); packet[5] = (uint8_t)(length + 8);
    packet[6] = packet[7] = 0;
    if (length) __builtin_memcpy(packet + 8, data, length);
    uint16_t checksum = net_ipv6_checksum(&path.source, &path.destination, 17, packet, length + 8);
    if (!checksum) checksum = 0xffff;
    packet[6] = (uint8_t)(checksum >> 8); packet[7] = (uint8_t)checksum;
    int hops = to.sin6_addr.s6_addr[0] == 0xff ? s->multicast_hops : s->unicast_hops;
    if (info && info->hops >= 0) hops = info->hops;
    ret = net_ipv6_output(s->net_ns, &path, 17, packet, length + 8, hops, to.sin6_flowinfo,
                          s->dont_fragment || s->mtu_discover == IPV6_PMTUDISC_DO, s->multicast_loop);
    kernel_free(packet);
    if (ret >= 0) udp_remember_transmit(s, to.sin6_addr.s6_addr[0] == 0xff ? 0 : path.ifindex);
    return ret < 0 ? ret : (int)length;
}

/** @copydoc task_udp_send_ex */
int task_udp_send_ex(struct task_file *file, const void *data, uint32_t length,
                      uint32_t flags, uint64_t address, uint32_t address_length,
                      const struct net_udp_tx_info *info)
{
    struct udp_socket *s = udp_from_file(file);
    if (!s) return -LINUX_EBADF;
    if (s->error) { int error = s->error; s->error = 0; return -error; }
    if (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL)) return -LINUX_EOPNOTSUPP;
    if (length > (s->ipv6 ? UDP6_MAX_PAYLOAD : UDP_MAX_PAYLOAD)) return -LINUX_EMSGSIZE;
    if (s->ipv6) return udp6_send(s, data, length, address, address_length, info);
    uint32_t ip = s->remote;
    uint16_t port = s->remote_port;
    if (address) {
        struct sockaddr_in to;
        int ret = import_address(address, address_length, &to);
        if (ret < 0) return ret;
        ip = swap32(to.sin_addr.s_addr); port = swap16(to.sin_port);
    } else if (!s->connected) return -LINUX_EDESTADDRREQ;
    return udp4_send(s, ip, port, data, length, info);
}

/** @brief Send UDP using the persistent socket routing and IP options.
 * @param file Pinned UDP OFD. @param data Borrowed payload. @param length Bytes.
 * @param flags Native send flags. @param address Optional user destination.
 * @param address_length Destination bytes.
 * @return Accepted bytes, negative errno, or user-memory prerequisite marker.
 */
int task_udp_send(struct task_file *file, const void *data, uint32_t length,
                   uint32_t flags, uint64_t address, uint32_t address_length)
{
    return task_udp_send_ex(file, data, length, flags, address, address_length, NULL);
}

/**
 * @brief Receive one queued UDP datagram or wait according to SO_RCVTIMEO.
 * @param file Open description owning the UDP endpoint.
 * @param data User-visible destination buffer.
 * @param length Destination capacity.
 * @param flags Supported receive flags.
 * @param address Optional source-address destination.
 * @param address_length Optional source-address length pointer.
 * @param source Optional caller-owned native sockaddr output.
 * @param source_length Optional actual source-size output.
 * @param info Optional caller-owned ingress metadata and realtime timestamp output.
 * @return Received length, zero for an empty datagram, or negative errno/status.
 * @note A negative timeval seconds value is stored as immediate timeout, distinct
 *       from the all-zero value, which keeps the default infinite wait.
 * Enabled timestamp delivery retains one sample across PEEK and format changes.
 */
static int udp_recv(struct task_file *file, void *data, uint32_t length,
                    uint32_t flags, uint64_t address, uint64_t address_length,
                    void *source, uint32_t *source_length, struct net_udp_rx_info *info)
{
    struct udp_socket *s = udp_from_file(file);
    if (!s) return -LINUX_EBADF;
    if (flags & ~(MSG_DONTWAIT | MSG_PEEK | MSG_TRUNC | MSG_WAITALL | MSG_ERRQUEUE))
        return -LINUX_EOPNOTSUPP;
    if (flags & MSG_ERRQUEUE)
        return udp_error_recv(s, data, length, flags, address, address_length,
                              source, source_length, info);
    if (s->error) { int error = s->error; s->error = 0; return -error; }
    net_poll_packets();
    if (!(file->flags & RELIEFOS_O_NONBLOCK) && !(flags & MSG_DONTWAIT) &&
        !s->receive_timeout_immediate) udp_check_reply(s);
    if (!s->head) {
        if (s->error) { int error = s->error; s->error = 0; return -error; }
        if ((file->flags & RELIEFOS_O_NONBLOCK) || (flags & MSG_DONTWAIT)) return -LINUX_EAGAIN;
        struct task_struct *task = sched_current_task();
        uint64_t now = time_ticks();
        if (!task->socket_io_deadline) {
            task->socket_io_timed = s->receive_timeout_immediate || s->receive_timeout != 0;
            task->socket_io_deadline = s->receive_timeout_immediate ? now :
                !s->receive_timeout || UINT64_MAX - now < s->receive_timeout
                    ? UINT64_MAX : now + s->receive_timeout;
        }
        if (now >= task->socket_io_deadline) return -LINUX_EAGAIN;
        sched_sleep_current_until(now + 1);
        return KERNEL_SYSCALL_BLOCKED;
    }
    struct udp_packet *packet = s->head;
    struct sockaddr_in6 source6 = {.sin6_family = AF_INET6, .sin6_port = swap16(packet->port),
        .sin6_addr = packet->source6,
        .sin6_scope_id = packet->source6.s6_addr[0] == 0xfe &&
                         (packet->source6.s6_addr[1] & 0xc0) == 0x80 ? packet->ifindex : 0};
    struct sockaddr_in source4 = {.sin_family=AF_INET,.sin_port=swap16(packet->port),
                                  .sin_addr={.s_addr=swap32(packet->source)}};
    if (address) {
        int ret = s->ipv6 ? udp6_export(address, address_length, &source6) :
                            export_address(address, address_length, packet->source, packet->port);
        if (ret < 0) return ret;
    }
    if (source && source_length) {
        *source_length = s->ipv6 ? sizeof(source6) : sizeof(source4);
        __builtin_memcpy(source, s->ipv6 ? (const void *)&source6 : (const void *)&source4, *source_length);
    }
    udp_timestamp(s, packet);
    if (info) *info = (struct net_udp_rx_info){.destination = packet->destination6,
        .ifindex = packet->ifindex, .hops = packet->hops,
        .ipv4 = packet->ipv4,
        .pktinfo = packet->ipv4 ? s->ipv4_pktinfo : s->recv_pktinfo,
        .hoplimit = packet->ipv4 ? s->ipv4_recvttl : s->recv_hoplimit,
        .old_hoplimit = s->ipv6 && !packet->ipv4 && s->recv_old_hoplimit,
        .timestamp_option = packet->timestamp_valid ? s->timestamp_option : 0,
        .timestamp = packet->timestamp};
    uint32_t copied = length < packet->length ? length : packet->length;
    __builtin_memcpy(data, packet->data, copied);
    int ret = (flags & MSG_TRUNC) ? (int)packet->length : (int)copied;
    if (!(flags & MSG_PEEK)) {
        s->head = packet->next;
        if (!s->head) s->tail = NULL;
        --s->queued;
        kernel_free(packet);
    }
    return ret;
}

/** @brief Import and atomically apply an IPv4 multicast interface or subscription.
 * @param s Retained creating-network endpoint. @param option Linux IP option.
 * @param pointer User request. @param length Request bytes.
 * @return Zero, negative errno or user-memory retry marker. Failed input preserves state. */
static int udp4_group_option(struct udp_socket *s, uint32_t option,
                             uint64_t pointer, uint32_t length)
{
    bool interface = option == IP_MULTICAST_IF;
    struct ip_mreqn request = {0};
    uint32_t bytes = length >= sizeof(request) ? sizeof(request) : sizeof(struct ip_mreq);
    if (interface && length < sizeof(struct ip_mreq)) bytes = sizeof(struct in_addr);
    if (length < bytes) return -LINUX_EINVAL;
    int result = socket_user_prepare(sched_current_task(), pointer, bytes, false);
    if (result) return result;
    if (!user_range_ok(pointer, bytes)) return -LINUX_EFAULT;
    if (bytes == sizeof(struct in_addr))
        __builtin_memcpy(&request.imr_address, (void *)(uintptr_t)pointer, bytes);
    else __builtin_memcpy(&request, (void *)(uintptr_t)pointer, bytes);
    if (request.imr_ifindex < 0) return -LINUX_EINVAL;
    uint32_t group = swap32(request.imr_multiaddr.s_addr);
    uint32_t source = swap32(request.imr_address.s_addr);
    uint32_t index = (uint32_t)request.imr_ifindex;
    if (!interface && !udp4_multicast(group)) return -LINUX_EINVAL;
    if (!index && source) {
        index = net_interface_for_ipv4(s->net_ns, source);
        if (!index) return -LINUX_EADDRNOTAVAIL;
    }
    if (index && !net_interface_exists(s->net_ns, index)) return -LINUX_ENODEV;
    if (interface) {
        s->ipv4_multicast_if = index;
        s->ipv4_multicast_source = source;
        return 0;
    }
    if (option == IP_ADD_MEMBERSHIP && !index) {
        struct net_ipv4_path path;
        result = net_ipv4_route_lookup(s->net_ns, group, source, 0, &path);
        if (result < 0) return result;
        index = path.ifindex;
    }
    unsigned free_slot = UDP6_GROUP_LIMIT;
    for (unsigned i = 0; i < UDP6_GROUP_LIMIT; ++i) {
        if (s->groups4[i].address == group && (!index || s->groups4[i].ifindex == index)) {
            if (option == IP_ADD_MEMBERSHIP) return -LINUX_EADDRINUSE;
            s->groups4[i].address = 0;
            s->groups4[i].ifindex = 0;
            return 0;
        }
        if (!s->groups4[i].address) free_slot = i;
    }
    if (option == IP_DROP_MEMBERSHIP) return -LINUX_EADDRNOTAVAIL;
    if (free_slot == UDP6_GROUP_LIMIT) return -LINUX_ENOBUFS;
    s->groups4[free_slot].address = group;
    s->groups4[free_slot].ifindex = index;
    return 0;
}

/** @brief Read or change IPv4 datagram options through checked user storage.
 * @param s Retained UDP endpoint under execution ownership.
 * @param set Select setsockopt. @param option Linux IPv4 option number.
 * @param pointer User option storage. @param length_or_pointer Length or socklen_t pointer.
 * @return Zero, negative errno, or a user-memory retry marker. Failed input preserves state.
 * IP_TOS keeps the low byte, accepts an empty input as zero and updates priority
 * when its integer input differs from the stored TOS. Short TOS queries return
 * one unsigned byte, while integer queries return the zero-extended TOS.
 * IP_FREEBIND normalizes nonzero input to true and permits non-local IPv4 bind.
 * Its short queries return one byte, and disabling it preserves an existing bind.
 * IP_UNICAST_IF stores a network-order interface index from the creating network,
 * affects output only, and requires exactly four input bytes. Zero clears it.
 */
static int udp4_option(struct udp_socket *s, bool set, uint32_t option,
                       uint64_t pointer, uint64_t length_or_pointer)
{
    uint32_t length = (uint32_t)length_or_pointer;
    struct task_struct *task = sched_current_task();
    if (!set) {
        int result = socket_user_length(task, length_or_pointer, &length);
        if (result) return result;
    }
    if ((int32_t)length < 0) return -LINUX_EINVAL;
    if (set && (option == IP_ADD_MEMBERSHIP || option == IP_DROP_MEMBERSHIP || option == IP_MULTICAST_IF))
        return udp4_group_option(s, option, pointer, length);
    int value = 0;
    if (set) {
        if (option == IP_UNICAST_IF && length != sizeof(value)) return -LINUX_EINVAL;
        if (!length && option != IP_TOS) return -LINUX_EINVAL;
        if (length) {
            uint32_t bytes = length < sizeof(value) ? 1 : sizeof(value);
            int result = socket_user_prepare(task, pointer, bytes, false);
            if (result) return result;
            if (!user_range_ok(pointer, bytes)) return -LINUX_EFAULT;
            __builtin_memcpy(&value, (void *)(uintptr_t)pointer, bytes);
        }
        switch (option) {
        case IP_TOS:
            if (s->ipv4_tos != value) {
                static const uint8_t priorities[4] = {0, 2, 6, 4};
                s->ipv4_tos = (uint8_t)value;
                s->priority = priorities[((unsigned)value >> 3) & 3u];
            }
            break;
        case IP_UNICAST_IF: {
            uint32_t index = swap32((uint32_t)value);
            if (index && !net_interface_exists(s->net_ns, index)) return -LINUX_EADDRNOTAVAIL;
            if (index && s->ifindex) return -LINUX_EINVAL;
            s->ipv4_unicast_if = index;
            break;
        }
        case IP_FREEBIND: s->ipv4_freebind = value != 0; break;
        case IP_RECVERR:
            s->ipv4_recverr = value != 0;
            if (!value) udp_errors_clear(s);
            break;
        case IP_TTL:
            if (value != -1 && (value < 1 || value > 255)) return -LINUX_EINVAL;
            s->ipv4_ttl = value == -1 ? 64 : value;
            break;
        case IP_MULTICAST_TTL:
            if (value < -1 || value > 255) return -LINUX_EINVAL;
            s->ipv4_multicast_ttl = value == -1 ? 1 : value;
            break;
        case IP_MULTICAST_LOOP: s->ipv4_multicast_loop = value != 0; break;
        case IP_MULTICAST_ALL:
            if (value != 0 && value != 1) return -LINUX_EINVAL;
            s->ipv4_multicast_all = value != 0;
            break;
        case IP_PKTINFO: s->ipv4_pktinfo = value != 0; break;
        case IP_RECVTTL: s->ipv4_recvttl = value != 0; break;
        case IP_MTU_DISCOVER:
            if (value < IP_PMTUDISC_DONT || value > IP_PMTUDISC_OMIT) return -LINUX_EINVAL;
            s->ipv4_mtu_discover = value;
            break;
        default: return -LINUX_ENOPROTOOPT;
        }
        return 0;
    }
    switch (option) {
    case IP_TOS: value = s->ipv4_tos; break;
    case IP_UNICAST_IF: value = (int)swap32(s->ipv4_unicast_if); break;
    case IP_FREEBIND: value = s->ipv4_freebind; break;
    case IP_RECVERR: value = s->ipv4_recverr; break;
    case IP_TTL: value = s->ipv4_ttl; break;
    case IP_MULTICAST_TTL: value = s->ipv4_multicast_ttl; break;
    case IP_MULTICAST_LOOP: value = s->ipv4_multicast_loop; break;
    case IP_MULTICAST_ALL: value = s->ipv4_multicast_all; break;
    case IP_MULTICAST_IF: value = (int)swap32(s->ipv4_multicast_source); break;
    case IP_PKTINFO: value = s->ipv4_pktinfo; break;
    case IP_RECVTTL: value = s->ipv4_recvttl; break;
    case IP_MTU_DISCOVER: value = s->ipv4_mtu_discover; break;
    default: return -LINUX_ENOPROTOOPT;
    }
    if ((option == IP_TOS || option == IP_FREEBIND) && length && length < sizeof(value)) length = 1;
    if (length > sizeof(value)) length = sizeof(value);
    int result = socket_user_prepare(task, pointer, length, true);
    if (result) return result;
    if (length && !user_range_writable(pointer, length)) return -LINUX_EFAULT;
    if (length) __builtin_memcpy((void *)(uintptr_t)pointer, &value, length);
    *(uint32_t *)(uintptr_t)length_or_pointer = length;
    return 0;
}

/** @brief Receive one datagram after validating any user source address.
 * @param file Pinned UDP OFD. @param data Validated output. @param length Capacity.
 * @param flags Receive flags. @param address Optional user sockaddr output.
 * @param address_length User socklen pointer when address is nonzero.
 * @return Bytes, negative errno, or blocked marker. */
int task_udp_recv(struct task_file *file, void *data, uint32_t length,
                  uint32_t flags, uint64_t address, uint64_t address_length)
{
    if (flags & MSG_ERRQUEUE) flags &= ~MSG_PEEK;
    return udp_recv(file,data,length,flags,address,address_length,NULL,NULL,NULL);
}

/** @brief Return the native UDP source address size.
 * @param file Pinned UDP OFD. @return Size or zero for an invalid description. */
uint32_t task_udp_address_size(const struct task_file *file)
{
    struct udp_socket *s = udp_from_file((struct task_file *)file);
    return !s ? 0 : s->ipv6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
}

/** @brief Receive a datagram into owned storage together with source and metadata.
 * @param file Pinned UDP OFD. @param data Kernel destination. @param length Capacity.
 * @param flags Receive flags. @param source Optional sockaddr storage.
 * @param source_length Optional source-size output. @param info Optional ingress
 * metadata and retained realtime timestamp output.
 * @return Bytes, errno, or blocked sentinel. Ordinary PEEK retains the packet and
 * timestamp. MSG_ERRQUEUE consumes one error even with external MSG_PEEK. */
int task_udp_recv_ex(struct task_file *file, void *data, uint32_t length, uint32_t flags,
                     void *source, uint32_t *source_length, struct net_udp_rx_info *info)
{
    if (flags & MSG_ERRQUEUE) flags &= ~MSG_PEEK;
    return udp_recv(file,data,length,flags,0,0,source,source_length,info);
}

#ifdef CONFIG_SWAP
/** @brief Receive one datagram into owned kernel payload and source buffers.
 * @param file Pinned UDP OFD. @param data Kernel destination. @param length
 * Capacity. @param flags Native receive flags. @param source Optional kernel
 * sockaddr. @return Byte count, blocking sentinel, or errno; PEEK retains it.
 */
int task_udp_recv_staged(struct task_file *file,void *data,uint32_t length,
                         uint32_t flags,struct sockaddr_in *source)
{
    if (source && task_udp_address_size(file) != sizeof(*source)) return -LINUX_EINVAL;
    uint32_t source_length = 0;
    return udp_recv(file,data,length,flags,0,0,source,source ? &source_length : NULL,NULL);
}
#endif

/** @brief Query a UDP OFD's queued data, send readiness and pending errors.
 * @param file Pinned OFD. @param events Requested poll bits. @return Ready bits. */
short task_udp_poll(struct task_file *file, short events)
{
    struct udp_socket *s = udp_from_file(file);
    if (!s) return POLLNVAL;
    net_poll_packets();
    if (events & POLLIN) udp_check_reply(s);
    return (events & POLLOUT) | (s->head ? (events & POLLIN) : 0) |
           (s->error || s->errors_head ? POLLERR : 0);
}

int task_udp_available(struct task_file *file)
{
    struct udp_socket *s = udp_from_file(file);
    return !s ? -LINUX_EBADF : s->head ? (int)s->head->length : 0;
}

/**
 * @brief Unregister a final UDP socket and release its memberships, queue and network.
 * @param file File description whose final reference is being released.
 */
void task_udp_release(struct task_file *file)
{
    struct udp_socket *s = udp_from_file(file);
    if (!s) return;
    struct udp_socket **link = &sockets;
    while (*link && *link != s) link = &(*link)->registry_next;
    if (*link == s) *link = s->registry_next;
    for (unsigned i = 0; i < UDP6_GROUP_LIMIT; ++i)
        if (s->groups[i].used)
            (void)net_ipv6_multicast_change(s->net_ns, &s->groups[i].address, s->groups[i].ifindex, -1);
    while (s->head) {
        struct udp_packet *p = s->head;
        s->head = p->next;
        kernel_free(p);
    }
    udp_errors_clear(s);
    put_net(s->net_ns);
    kernel_free(s);
    file->aux = 0;
}

/** @brief Read or change implemented IPv6 datagram options using checked user storage.
 * @param s UDP endpoint. @param set True for setsockopt. @param option IPv6 option number.
 * @param pointer User value. @param length_or_pointer Input length or user socklen_t.
 * @return Zero or a negative Linux errno. IPV6_UNICAST_IF uses a network-order
 * interface index and requires exactly four input bytes. Its creating-network
 * output selection leaves receive filtering intact. Zero clears it. */
static int udp6_option(struct udp_socket *s, bool set, uint32_t option,
                       uint64_t pointer, uint64_t length_or_pointer)
{
    uint32_t length = (uint32_t)length_or_pointer;
    struct task_struct *task = sched_current_task();
    if (!set) { int ret = socket_user_length(task, length_or_pointer, &length); if (ret) return ret; }
    if ((int32_t)length < 0) return -LINUX_EINVAL;
    if (set && (option == IPV6_JOIN_GROUP || option == IPV6_LEAVE_GROUP)) {
        struct ipv6_mreq group;
        if (length < sizeof(group)) return -LINUX_EINVAL;
        int ret = socket_user_prepare(task, pointer, sizeof(group), false); if (ret) return ret;
        if (!user_range_ok(pointer, sizeof(group))) return -LINUX_EFAULT;
        __builtin_memcpy(&group, (void *)(uintptr_t)pointer, sizeof(group));
        if (group.ipv6mr_multiaddr.s6_addr[0] != 0xff || group.ipv6mr_ifindex < 0) return -LINUX_EINVAL;
        uint32_t ifindex = group.ipv6mr_ifindex ? (uint32_t)group.ipv6mr_ifindex : s->multicast_if;
        if (!ifindex) ifindex = s->ifindex ? (uint32_t)s->ifindex :
            net_interface_next(s->net_ns, NET_IF_LOOPBACK);
        unsigned slot = UDP6_GROUP_LIMIT, empty = UDP6_GROUP_LIMIT;
        for (unsigned i = 0; i < UDP6_GROUP_LIMIT; ++i) {
            if (!s->groups[i].used && empty == UDP6_GROUP_LIMIT) empty = i;
            if (s->groups[i].used && s->groups[i].ifindex == ifindex &&
                !__builtin_memcmp(&s->groups[i].address, &group.ipv6mr_multiaddr, sizeof(group.ipv6mr_multiaddr))) slot = i;
        }
        bool join = option == IPV6_JOIN_GROUP;
        if (join && slot != UDP6_GROUP_LIMIT) return -LINUX_EADDRINUSE;
        if (!join && slot == UDP6_GROUP_LIMIT) return -LINUX_EADDRNOTAVAIL;
        if (join && empty == UDP6_GROUP_LIMIT) return -LINUX_ENOBUFS;
        ret = net_ipv6_multicast_change(s->net_ns, &group.ipv6mr_multiaddr, ifindex, join ? 1 : -1);
        if (ret < 0) return ret;
        if (join) { s->groups[empty].address = group.ipv6mr_multiaddr; s->groups[empty].ifindex = ifindex; s->groups[empty].used = true; }
        else s->groups[slot].used = false;
        return 0;
    }
    int value = 0;
    if (set) {
        if (length < sizeof(value) ||
            (option == IPV6_UNICAST_IF && length != sizeof(value))) return -LINUX_EINVAL;
        int ret = socket_user_prepare(task, pointer, sizeof(value), false); if (ret) return ret;
        if (!user_range_ok(pointer, sizeof(value))) return -LINUX_EFAULT;
        __builtin_memcpy(&value, (void *)(uintptr_t)pointer, sizeof(value));
        switch (option) {
        case IPV6_UNICAST_IF: {
            uint32_t index = swap32((uint32_t)value);
            if (index && !net_interface_exists(s->net_ns, index)) return -LINUX_EADDRNOTAVAIL;
            if (index && s->ifindex) return -LINUX_EINVAL;
            s->ipv6_unicast_if = index;
            break;
        }
        case IPV6_V6ONLY: if (s->bound) return -LINUX_EINVAL; s->v6only = value != 0; break;
        case IPV6_UNICAST_HOPS: if (value < -1 || value > 255) return -LINUX_EINVAL; s->unicast_hops = value; break;
        case IPV6_MULTICAST_HOPS: if (value < -1 || value > 255) return -LINUX_EINVAL; s->multicast_hops = value; break;
        case IPV6_MULTICAST_IF: if (value < 0 || (value && !net_interface_exists(s->net_ns, (uint32_t)value))) return -LINUX_ENODEV; s->multicast_if = (uint32_t)value; break;
        case IPV6_MULTICAST_LOOP: if (value != 0 && value != 1) return -LINUX_EINVAL; s->multicast_loop = value != 0; break;
        case IPV6_RECVPKTINFO: s->recv_pktinfo = value != 0; break;
        case IPV6_RECVERR:
            s->ipv6_recverr = value != 0;
            if (!value) udp_errors_clear(s);
            break;
        case IPV6_RECVHOPLIMIT: s->recv_hoplimit = value != 0; break;
        case IPV6_2292HOPLIMIT: s->recv_old_hoplimit = value != 0; break;
        case IPV6_DONTFRAG: s->dont_fragment = value != 0; break;
        case IPV6_MTU_DISCOVER:
            if (value != IPV6_PMTUDISC_DONT && value != IPV6_PMTUDISC_WANT && value != IPV6_PMTUDISC_DO)
                return -LINUX_EINVAL;
            s->mtu_discover = value; break;
        default: return -LINUX_ENOPROTOOPT;
        }
        return 0;
    }
    switch (option) {
    case IPV6_UNICAST_IF: value = (int)swap32(s->ipv6_unicast_if); break;
    case IPV6_V6ONLY: value = s->v6only; break;
    case IPV6_UNICAST_HOPS: value = s->unicast_hops; break;
    case IPV6_MULTICAST_HOPS: value = s->multicast_hops; break;
    case IPV6_MULTICAST_IF: value = (int)s->multicast_if; break;
    case IPV6_MULTICAST_LOOP: value = s->multicast_loop; break;
    case IPV6_RECVPKTINFO: value = s->recv_pktinfo; break;
    case IPV6_RECVERR: value = s->ipv6_recverr; break;
    case IPV6_RECVHOPLIMIT: value = s->recv_hoplimit; break;
    case IPV6_2292HOPLIMIT: value = s->recv_old_hoplimit; break;
    case IPV6_DONTFRAG: value = s->dont_fragment; break;
    case IPV6_MTU_DISCOVER: value = s->mtu_discover; break;
    case IPV6_MTU: {
        struct net_ipv6_path path;
        if (!s->connected || udp6_mapped(&s->remote6)) return -LINUX_ENOTCONN;
        int ret = net_ipv6_route(s->net_ns, &s->remote6, s->remote_scope6 ? s->remote_scope6 :
                s->ifindex ? (uint32_t)s->ifindex : s->ipv6_unicast_if, &s->local6, &path);
        if (ret < 0) return ret;
        value = (int)path.mtu;
        break;
    }
    default: return -LINUX_ENOPROTOOPT;
    }
    if (length > sizeof(value)) length = sizeof(value);
    int ret = socket_user_prepare(task, pointer, length, true); if (ret) return ret;
    if (length && !user_range_writable(pointer, length)) return -LINUX_EFAULT;
    if (length) __builtin_memcpy((void *)(uintptr_t)pointer, &value, length);
    *(uint32_t *)(uintptr_t)length_or_pointer = length;
    return 0;
}

/**
 * @brief Create UDP sockets retaining their network and dispatch against that scope.
 * @param number Native syscall number.
 * @param a0 First syscall argument.
 * @param a1 Second syscall argument.
 * @param a2 Third syscall argument.
 * @param a3 Fourth syscall argument.
 * @param a4 Fifth syscall argument.
 * @param a5 Sixth syscall argument.
 * @return Syscall result or negative errno.
 * SO_PRIORITY accepts 0 through 6 without privileges. Other signed values
 * require CAP_NET_RAW or CAP_NET_ADMIN in the socket's creating network owner.
 * SO_TIMESTAMP_OLD/NEW select mutually exclusive timeval control-message formats.
 */
int64_t syscall_udp(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                    uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a5;
    struct task_struct *task = sched_current_task();
    if (!task) return -LINUX_EPERM;
    if (number == __NR_socket) {
        if (a2 && a2 != 17) return -LINUX_EPROTONOSUPPORT;
        if (a1 & ~(uint32_t)(SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -LINUX_EINVAL;
        struct udp_socket *s = kernel_malloc(sizeof(*s));
        if (!s) return -LINUX_ENOMEM;
        struct task_file *file;
        int fd = task_allocate_fd(task, 0, &file);
        if (fd < 0) { kernel_free(s); return fd; }
        *s = (struct udp_socket){.net_ns = get_net(task->nsproxy->net_ns),
            .uid = task->euid, .ino = (3ULL << 60) | ++proc_udp_ino,
            .ipv6 = (int)a0 == AF_INET6, .unicast_hops = -1, .multicast_hops = 1,
            .mtu_discover = IPV6_PMTUDISC_WANT, .multicast_loop = true,
            .ipv4_ttl = 64, .ipv4_multicast_ttl = 1,
            .ipv4_mtu_discover = IP_PMTUDISC_WANT, .ipv4_multicast_loop = true,
            .ipv4_multicast_all = true};
        if (!sockets) sockets = s;
        else {
            struct udp_socket *tail = sockets;
            while (tail->registry_next) tail = tail->registry_next;
            tail->registry_next = s;
        }
        file->flags = TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_SOCKET_INET | RELIEFOS_O_RDWR |
            (a1 & SOCK_NONBLOCK ? RELIEFOS_O_NONBLOCK : 0);
        task_fd_set_descriptor_flags(task, fd, (a1 & SOCK_CLOEXEC) != 0);
        file->kind = TASK_FILE_KIND_UDP;
        task_socket_inode_init(file, task, s->ino);
        file->aux = (uintptr_t)s;
        file->node.type = RELIEFOS_FS_TYPE_DEVICE;
        return fd;
    }
#ifdef CONFIG_SWAP
    struct task_file *file = task_file_for_io(task, (int32_t)a0);
#else
    struct task_file *file = task_file_for_fd(task, (int32_t)a0);
#endif
    struct udp_socket *s = udp_from_file(file);
    if (!s) return -LINUX_EBADF;
    if (number == __NR_bind || number == __NR_connect) {
#ifdef CONFIG_SWAP
        if(number==__NR_connect && a2>=2) {
            int prep=socket_user_prepare(task,a1,2,false);
            if(prep==KERNEL_SYSCALL_SWAP_CONTENDED)return prep;
        }
#endif
        if (number == __NR_connect && a2 >= 2 && user_range_ok(a1, 2) &&
            *(uint16_t *)(uintptr_t)a1 == AF_UNSPEC) { s->connected = false; return 0; }
        if (s->ipv6) {
            struct sockaddr_in6 address;
            int ret = udp6_import(a1, (uint32_t)a2, &address);
            if (ret < 0) return ret;
            if (number == __NR_bind) return udp6_bind(s, &address);
            if (udp6_mapped(&address.sin6_addr) && s->v6only) return -LINUX_ENETUNREACH;
            if (!s->bound && (ret = bind_port(s, 0, 0)) < 0) return ret;
            if (address.sin6_scope_id && s->ifindex && address.sin6_scope_id != (uint32_t)s->ifindex)
                return -LINUX_EINVAL;
            s->remote6 = address.sin6_addr; s->remote_scope6 = address.sin6_scope_id;
            s->remote = udp6_mapped(&address.sin6_addr) ? udp6_unmap(&address.sin6_addr) : 0;
            s->remote_port = swap16(address.sin6_port); s->connected = true;
            return 0;
        }
        struct sockaddr_in address;
        int ret = import_address(a1, (uint32_t)a2, &address);
        if (ret < 0) return ret;
        uint32_t ip = swap32(address.sin_addr.s_addr);
        uint16_t port = swap16(address.sin_port);
        if (number == __NR_bind) return bind_port(s, ip, port);
        if (!s->bound && (ret = bind_port(s, 0, 0)) < 0) return ret;
        s->remote = ip; s->remote_port = port; s->connected = true;
        return 0;
    }
    if (number == __NR_getsockname || number == __NR_getpeername) {
        if (number == __NR_getpeername && !s->connected) return -LINUX_ENOTCONN;
        if (s->ipv6) {
            struct sockaddr_in6 address = {.sin6_family = AF_INET6,
                .sin6_addr = number == __NR_getsockname ? s->local6 : s->remote6,
                .sin6_port = swap16(number == __NR_getsockname ? s->port : s->remote_port),
                .sin6_scope_id = number == __NR_getsockname ? s->scope6 : s->remote_scope6};
            if (number == __NR_getsockname && udp6_any(&address.sin6_addr) && s->connected) {
                if (udp6_mapped(&s->remote6)) {
                    struct net_ipv4_path path;
                    if (!net_ipv4_route_lookup(s->net_ns, s->remote, s->local,
                                               s->ifindex ? (uint32_t)s->ifindex : s->ipv4_unicast_if, &path))
                        address.sin6_addr = udp6_map(path.source);
                } else {
                    struct net_ipv6_path path;
                    uint32_t scope = s->remote_scope6 ? s->remote_scope6 :
                        s->ifindex ? (uint32_t)s->ifindex : s->ipv6_unicast_if;
                    if (!net_ipv6_route(s->net_ns, &s->remote6, scope, &s->local6, &path))
                        address.sin6_addr = path.source;
                }
            }
            return udp6_export(a1, a2, &address);
        }
        uint32_t local = s->local;
        if (!local && s->connected) {
            struct net_ipv4_path path;
            if (!net_ipv4_route_lookup(s->net_ns, s->remote, 0,
                                       s->ifindex ? (uint32_t)s->ifindex : s->ipv4_unicast_if, &path))
                local = path.source;
        }
        return export_address(a1, a2, number == __NR_getsockname ? local : s->remote,
                               number == __NR_getsockname ? s->port : s->remote_port);
    }
    if (number == __NR_setsockopt || number == __NR_getsockopt) {
        if (a1 == SOL_IP)
            return udp4_option(s, number == __NR_setsockopt, (uint32_t)a2, a3, a4);
        if (s->ipv6 && a1 == SOL_IPV6)
            return udp6_option(s, number == __NR_setsockopt, (uint32_t)a2, a3, a4);
        if (a1 != SOL_SOCKET) return -LINUX_ENOPROTOOPT;
        bool set = number == __NR_setsockopt;
        uint32_t length;
        if (set) length = (uint32_t)a4;
        else {
            int prep=socket_user_length(task,a4,&length);if(prep)return prep;
        }
        if ((int32_t)length < 0) return -LINUX_EINVAL;
        if (a2 == SO_BINDTODEVICE || a2 == SO_BINDTOIFINDEX) {
            uint32_t index = (uint32_t)s->ifindex;
            int result = net_interface_device_option(s->net_ns, set, (uint32_t)a2, a3, a4, &index);
            if (!result && set) s->ifindex = (int)index;
            return result;
        }
        int value = 0;
        if (a2 == SO_RCVTIMEO || a2 == SO_RCVTIMEO_NEW) {
            int64_t tv[2];
            uint64_t *timeout = &s->receive_timeout;
            if (set) {
                if (length < sizeof(tv)) return -LINUX_EINVAL;
                int prep=socket_user_prepare(task,a3,sizeof(tv),false);if(prep)return prep;
                if (!user_range_ok(a3, sizeof(tv))) return -LINUX_EFAULT;
                __builtin_memcpy(tv, (void *)(uintptr_t)a3, sizeof(tv));
                if (tv[1] < 0 || tv[1] >= 1000000) return -LINUX_EDOM;
                if (tv[0] < 0) {
                    *timeout = 0;
                    s->receive_timeout_immediate = true;
                } else {
                    uint64_t seconds = (uint64_t)tv[0];
                    *timeout = seconds > (UINT64_MAX - RELIEFNT_TICK_HZ) / RELIEFNT_TICK_HZ
                        ? UINT64_MAX : seconds * RELIEFNT_TICK_HZ +
                          ((uint64_t)tv[1] * RELIEFNT_TICK_HZ + 999999) / 1000000;
                    s->receive_timeout_immediate = false;
                }
                return 0;
            }
            tv[0] = *timeout / RELIEFNT_TICK_HZ;
            tv[1] = (*timeout % RELIEFNT_TICK_HZ) * 1000000 / RELIEFNT_TICK_HZ;
            if (length > sizeof(tv)) length = sizeof(tv);
            int prep=socket_user_prepare(task,a3,length,true);if(prep)return prep;
            if (length && !user_range_writable(a3, length)) return -LINUX_EFAULT;
            __builtin_memcpy((void *)(uintptr_t)a3, tv, length);
            *(uint32_t *)(uintptr_t)a4 = length;
            return 0;
        }
        if (set) {
            if (length < 4) return -LINUX_EINVAL;
            int prep=socket_user_prepare(task,a3,4,false);if(prep)return prep;
            if (!user_range_ok(a3, 4)) return -LINUX_EFAULT;
            value = *(int *)(uintptr_t)a3;
            if (a2 == SO_REUSEADDR) s->reuse = value != 0;
            else if (a2 == UDP_SO_BROADCAST) s->broadcast = value != 0;
            else if (a2 == SO_TIMESTAMP_OLD || a2 == SO_TIMESTAMP_NEW)
                s->timestamp_option = value ? (uint32_t)a2 : 0;
            else if (a2 == SO_PRIORITY) {
                struct user_namespace *owner = s->net_ns ? s->net_ns->user_ns : NULL;
                if ((value < 0 || value > 6) &&
                    !task_ns_capable(task, owner, CAP_NET_RAW) &&
                    !task_ns_capable(task, owner, CAP_NET_ADMIN)) return -LINUX_EPERM;
                s->priority = value;
            }
            else return -LINUX_ENOPROTOOPT;
            return 0;
        }
        if (a2 == SO_TYPE) value = SOCK_DGRAM;
        else if (a2 == SO_DOMAIN) value = s->ipv6 ? AF_INET6 : AF_INET;
        else if (a2 == SO_PROTOCOL) value = 17;
        else if (a2 == SO_ERROR) value = s->error;
        else if (a2 == SO_REUSEADDR) value = s->reuse;
        else if (a2 == UDP_SO_BROADCAST) value = s->broadcast;
        else if (a2 == SO_PRIORITY) value = s->priority;
        else if (a2 == SO_TIMESTAMP_OLD || a2 == SO_TIMESTAMP_NEW)
            value = s->timestamp_option == a2;
        else return -LINUX_ENOPROTOOPT;
        if (length > 4) length = 4;
        int prep=socket_user_prepare(task,a3,length,true);if(prep)return prep;
        if (length && !user_range_writable(a3, length)) return -LINUX_EFAULT;
        if (length) __builtin_memcpy((void *)(uintptr_t)a3, &value, length);
        *(uint32_t *)(uintptr_t)a4 = length;
        if (a2 == SO_ERROR) s->error = 0;
        return 0;
    }
    return -LINUX_EOPNOTSUPP;
}

/** @brief Match a validated ICMPv6 quote to its originating UDP endpoint.
 * @param ns Borrowed ingress network, NULL for the initial network.
 * @param ifindex Ingress link or zero for no link filter.
 * @param source Original local address. @param destination Original peer address.
 * @param source_port Original local port. @param destination_port Original peer port.
 * @param error Positive errno. @param mtu Reported path MTU or zero. */
void net_udp6_error_on(struct net *ns, uint32_t ifindex, const struct in6_addr *source,const struct in6_addr *destination,
                    uint16_t source_port,uint16_t destination_port,int error,uint32_t mtu)
{
    (void)mtu;
    for (struct udp_socket *s = sockets; s; s = s->registry_next) {
        if (s->net_ns != ns || !s->ipv6 || !s->bound || s->port != source_port ||
            (ifindex && ((s->ifindex && (uint32_t)s->ifindex != ifindex) ||
                         (s->scope6 && s->scope6 != ifindex) ||
                         (s->remote_scope6 && s->remote_scope6 != ifindex))) ||
            (!udp6_any(&s->local6) && __builtin_memcmp(&s->local6, source, sizeof(*source))) ||
            (s->connected && (s->remote_port != destination_port ||
                              __builtin_memcmp(&s->remote6, destination, sizeof(*destination))))) continue;
        s->error = error;
        kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_UDP,
                                        (uintptr_t)s, POLLERR);
    }
    kernel_poll_readiness_notify();
}

/** @brief Render IPv6 UDP endpoints and their actual queued byte counts.
 * @param ns Borrowed network, NULL for the initial network.
 * @param stream Caller-owned proc output slice. */
void net_udp6_proc_emit(struct net *ns, struct text_stream *stream)
{
    text_string(stream,"  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    uint32_t index = 0;
    for (struct udp_socket *u = sockets; u; u = u->registry_next) {
        if (u->net_ns != ns || !u->ipv6 || !u->bound) continue;
        uint64_t queued = 0; for (struct udp_packet *p = u->head; p; p = p->next) queued += p->length;
        text_unsigned(stream,index++); text_string(stream,": ");
        for (unsigned i = 0; i < 16; i += 4) { uint32_t word; __builtin_memcpy(&word,u->local6.s6_addr+i,4); text_hex(stream,word,8); }
        text_string(stream,":"); text_hex(stream,u->port,4); text_string(stream," ");
        for (unsigned i = 0; i < 16; i += 4) { uint32_t word; __builtin_memcpy(&word,u->remote6.s6_addr+i,4); text_hex(stream,word,8); }
        text_string(stream,":"); text_hex(stream,u->remote_port,4); text_string(stream,u->connected ? " 01 " : " 07 ");
        text_string(stream,"00000000:"); text_hex(stream,queued,8); text_string(stream," 00:00000000 00000000 ");
        text_unsigned(stream,u->uid); text_string(stream," 0 "); text_unsigned(stream,u->ino); text_string(stream,"\n");
    }
}

/** @brief Render registered UDP endpoints and their actual queued payloads.
 * @param ns Borrowed network, NULL for the initial network.
 * @param s Output, execution-owned; stable numeric IDs never expose pointers.
 */
void net_udp_proc_emit(struct net *ns, struct text_stream *s)
{
    text_string(s, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   "
                   "uid  timeout inode\n");
    uint32_t index = 0;
    for (struct udp_socket *u = sockets; u; u = u->registry_next) {
        if (u->net_ns != ns || !u->bound || u->ipv6)
            continue;
        uint64_t queued = 0;
        for (struct udp_packet *p = u->head; p; p = p->next)
            queued += p->length;
        text_unsigned(s, index++);
        text_string(s, ": ");
        text_hex(s, __builtin_bswap32(u->local), 8);
        text_string(s, ":");
        text_hex(s, u->port, 4);
        text_string(s, " ");
        text_hex(s, __builtin_bswap32(u->remote), 8);
        text_string(s, ":");
        text_hex(s, u->remote_port, 4);
        text_string(s, u->connected ? " 01 " : " 07 ");
        text_string(s, "00000000:");
        text_hex(s, queued, 8);
        text_string(s, " 00:00000000 00000000 ");
        text_unsigned(s, u->uid);
        text_string(s, " 0 ");
        text_unsigned(s, u->ino);
        text_string(s, "\n");
    }
}
/** @brief Emit loopback datagram packet/byte counters in net/dev format.
 * @param ns Borrowed network, NULL for the initial network.
 * @param s Required output; execution ownership, no polling or allocation.
 */
void net_loopback_proc_emit(struct net *ns, struct text_stream *s)
{
    uint64_t bytes = ns ? ns->udp_loopback_bytes : loopback_bytes;
    uint64_t packets = ns ? ns->udp_loopback_packets : loopback_packets;
    text_string(s, "    lo: ");
    text_unsigned(s, bytes);
    text_string(s, " ");
    text_unsigned(s, packets);
    text_string(s, " 0 0 0 0 0 0 ");
    text_unsigned(s, bytes);
    text_string(s, " ");
    text_unsigned(s, packets);
    text_string(s, " 0 0 0 0 0 0\n");
}

/** @brief Deliver an initial-network compatibility ICMPv6 quote without a link filter.
 * @param source Quoted local address. @param destination Quoted peer.
 * @param source_port Local port. @param destination_port Peer port.
 * @param error Positive errno. @param mtu Reported MTU. */
void net_udp6_error(const struct in6_addr *source, const struct in6_addr *destination,
                    uint16_t source_port, uint16_t destination_port, int error, uint32_t mtu)
{
    net_udp6_error_on(NULL, 0, source, destination, source_port, destination_port, error, mtu);
}

/** @brief Wake only UDP endpoints explicitly tied to a removed interface.
 * @param ns Borrowed network, NULL for the initial network.
 * @param ifindex Removed non-reused interface index. */
void net_udp_device_detached(struct net *ns, uint32_t ifindex)
{
    for (struct udp_socket *s = sockets; s; s = s->registry_next) {
        if (s->net_ns != ns) continue;
        if ((uint32_t)s->ifindex == ifindex || s->scope6 == ifindex || s->remote_scope6 == ifindex)
        {
            s->error = LINUX_ENETDOWN;
            kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_UDP,
                                            (uintptr_t)s, POLLERR);
        }
    }
    kernel_poll_readiness_notify();
}
