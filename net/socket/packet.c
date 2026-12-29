/* Raw IPv4 and Ethernet sockets. Serialized by the kernel execution lock. */
#include <reliefnt/net_packet.h>
#include <reliefnt/net.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/e1000.h>
#include <reliefnt/net_device.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/heap.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/socket_usercopy.h>
#include <reliefnt/time.h>
#include <reliefnt/futex.h>
#include <reliefnt/wait.h>
#include <linux/socket.h>
#include <linux/in.h>
#include <linux/if_packet.h>
#include <linux/capability.h>
#include <linux/poll.h>
#include <linux/errno.h>
#include "filter.h"

#define PACKET_LIMIT 64u
#define PACKET_QUEUE_LIMIT 32u
#define PACKET_SOL_RAW 255
#define PACKET_ICMP6_FILTER 1
#ifndef IPV6_2292HOPLIMIT
#define IPV6_2292HOPLIMIT 8
#endif
struct packet_message {
    struct packet_message *next;
    uint32_t length;
    uint32_t original_length;
    struct linux_timeval timestamp;
    bool timestamp_valid;
    struct sockaddr_ll link;
    struct sockaddr_in ip;
    struct sockaddr_in6 ip6;
    struct in6_addr destination6;
    uint32_t ifindex;
    uint8_t hops;
    uint8_t data[];
};
struct packet_membership {
    struct packet_membership *next;
    struct packet_mreq request;
    uint32_t references;
};
struct packet_error {
    struct packet_error *next;
    struct net_udp_error_info info;
    struct sockaddr_in6 destination;
    uint32_t length;
    uint8_t data[];
};
struct packet_socket {
    struct net_namespace *net_ns;
    int domain, type, protocol, ifindex;
    uint32_t local_ip, remote_ip;
    uint32_t uid;
    uint64_t ino;
    int error;
    int priority;
    uint32_t timestamp_option;
    bool auxdata;
    struct socket_filter *filter;
    struct packet_membership *memberships;
    struct in6_addr local6, remote6;
    uint32_t scope6, remote_scope6, multicast_if;
    uint16_t ping_id;
    int checksum_offset, unicast_hops, multicast_hops, mtu_discover;
    bool bound6, connected6, recv_pktinfo, recv_hoplimit, recv_old_hoplimit, dont_fragment, multicast_loop;
    bool recv_error;
    bool timeout_immediate;
    uint32_t icmp6_filter[8];
    struct { struct in6_addr address; uint32_t ifindex; bool used; } groups[16];
    bool hdrincl, broadcast;
    uint64_t timeout;
    unsigned queued;
    struct packet_message *head, *tail;
    unsigned errors_queued;
    struct packet_error *errors_head, *errors_tail;
};
static struct packet_socket *sockets[PACKET_LIMIT];
static uint64_t packet_ino;

/** @brief Release an endpoint's error queue while preserving its pending errno.
 * @param s Execution-owned socket. Ordinary received packets survive. */
static void packet_errors_clear(struct packet_socket *s)
{
    while (s->errors_head) {
        struct packet_error *error = s->errors_head;
        s->errors_head = error->next;
        kernel_free(error);
    }
    s->errors_tail = NULL;
    s->errors_queued = 0;
}

/** @brief Receive owned IPv6 error metadata independently of the data queue.
 * @param s Execution-owned IPv6 endpoint. @param data Writable payload buffer.
 * @param length Buffer capacity. @param flags Receive flags, with internal PEEK supported.
 * @param address Optional user destination sockaddr. @param address_length User socklen pointer.
 * @param source Optional kernel sockaddr output. @param source_length Optional native size output.
 * @param info Optional extended-error output. @return Copied/full length or negative errno.
 * All user outputs are prepared before consuming an error. Empty queues return EAGAIN.
 */
static int packet_error_recv(struct packet_socket *s, void *data, uint32_t length,
    uint32_t flags, uint64_t address, uint64_t address_length,
    void *source, uint32_t *source_length, struct net_udp_rx_info *info)
{
    net_poll_packets();
    struct packet_error *error = s->errors_head;
    if (!error) return -LINUX_EAGAIN;
    if (address) {
        uint32_t capacity;
        int result = socket_user_length(sched_current_task(), address_length, &capacity);
        if (result) return result;
        if ((int32_t)capacity < 0) return -LINUX_EINVAL;
        uint32_t copied = capacity < sizeof(error->destination) ? capacity : sizeof(error->destination);
        result = socket_user_prepare(sched_current_task(), address, copied, true);
        if (result) return result;
        if (copied && !user_range_writable(address, copied)) return -LINUX_EFAULT;
        if (copied) __builtin_memcpy((void *)(uintptr_t)address, &error->destination, copied);
        *(uint32_t *)(uintptr_t)address_length = sizeof(error->destination);
    }
    if (source && source_length) {
        __builtin_memcpy(source, &error->destination, sizeof(error->destination));
        *source_length = sizeof(error->destination);
    }
    if (info) *info = (struct net_udp_rx_info){.error_queue = true, .extended = error->info};
    uint32_t copied = length < error->length ? length : error->length;
    if (copied) __builtin_memcpy(data, error->data, copied);
    int result = flags & MSG_TRUNC ? (int)error->length : (int)copied;
    if (!(flags & MSG_PEEK)) {
        s->errors_head = error->next;
        if (!s->errors_head) s->errors_tail = NULL;
        --s->errors_queued;
        s->error = s->errors_head ? (int)s->errors_head->info.error.ee_errno : 0;
        kernel_free(error);
    }
    return result;
}

/** @brief Retain an enabled socket's realtime sample in its queued datagram.
 * @param s Borrowed endpoint. @param m Owned queued or newly allocated packet.
 * Lazy sampling also covers enabling timestamps after arrival and keeps PEEK stable.
 */
static void packet_timestamp(const struct packet_socket *s, struct packet_message *m)
{
    if (!s->timestamp_option || m->timestamp_valid) return;
    struct linux_timespec now;
    if (time_clock_get(LINUX_CLOCK_REALTIME, &now)) return;
    m->timestamp = (struct linux_timeval){now.tv_sec, now.tv_nsec / 1000};
    m->timestamp_valid = true;
}

/** @brief Admit extra link multicast through subscriptions shared by a device.
 * @param ns Ingress network. @param ifindex Ingress device. @param frame Ethernet header.
 * @param protocol Network-order EtherType. @return True for an admitted frame.
 * Broad-multicast hardware is narrowed in software. Existing IPv4/IPv6 multicast
 * reception remains available to their protocol stacks and packet taps.
 */
static bool packet_multicast_admitted(struct net_namespace *ns, uint32_t ifindex,
                                      const uint8_t *frame, uint16_t protocol)
{
    static const uint8_t broadcast[6] = {255, 255, 255, 255, 255, 255};
    if (!(frame[0] & 1) || !__builtin_memcmp(frame, broadcast, sizeof(broadcast)) ||
        protocol == __builtin_bswap16(0x0800) || protocol == __builtin_bswap16(0x86dd)) return true;
    for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
        const struct packet_socket *s = sockets[i];
        if (!s || s->net_ns != ns) continue;
        for (const struct packet_membership *m = s->memberships; m; m = m->next) {
            if ((uint32_t)m->request.mr_ifindex != ifindex) continue;
            if (!__builtin_memcmp(m->request.mr_address, frame, 6)) return true;
        }
    }
    return false;
}

/** @brief Change one retained-network device subscription with duplicate references.
 * @param s Endpoint owning the subscription. @param add True to acquire a reference.
 * @param pointer User packet_mreq. @param length Native input size.
 * @return Zero, errno, or a user-memory prerequisite marker. Failed additions are atomic.
 */
static int packet_membership_change(struct packet_socket *s, bool add,
                                     uint64_t pointer, uint64_t length)
{
    if ((int32_t)length < (int32_t)sizeof(struct packet_mreq)) return -LINUX_EINVAL;
    struct packet_mreq request;
    int ret = socket_user_import(sched_current_task(), pointer, &request, sizeof(request));
    if (ret) return ret;
    if (request.mr_alen > sizeof(request.mr_address)) return -LINUX_EINVAL;
    if (add) {
        if (request.mr_ifindex <= 0 || !net_interface_exists(s->net_ns, (uint32_t)request.mr_ifindex))
            return -LINUX_ENODEV;
        if (request.mr_type != PACKET_MR_MULTICAST || request.mr_alen != 6 ||
            !(request.mr_address[0] & 1))
            return -LINUX_EINVAL;
    }
    struct packet_membership **link = &s->memberships;
    while (*link) {
        struct packet_membership *m = *link;
        if (m->request.mr_ifindex == request.mr_ifindex && m->request.mr_type == request.mr_type &&
            m->request.mr_alen == request.mr_alen &&
            !__builtin_memcmp(m->request.mr_address, request.mr_address, request.mr_alen)) {
            if (add) {
                if (m->references == UINT32_MAX) return -LINUX_ENOBUFS;
                ++m->references;
            } else if (!--m->references) {
                *link = m->next;
                kernel_free(m);
            }
            return 0;
        }
        link = &m->next;
    }
    if (!add) return 0;
    struct packet_membership *m = kernel_malloc(sizeof(*m));
    if (!m) return -LINUX_ENOBUFS;
    *m = (struct packet_membership){.request = request, .references = 1};
    *link = m;
    return 0;
}

/** @brief Test for an unspecified network-order IPv6 address.
 * @param address Address to inspect. @return True when all octets are zero. */
static bool packet6_any(const struct in6_addr *address)
{
    static const struct in6_addr zero = {0};
    return !__builtin_memcmp(address, &zero, sizeof(zero));
}

/** @brief Resolve the raw socket owned by a pinned description.
 * @param file Description or NULL.
 * @return Socket pointer or NULL for another descriptor kind.
 */
static struct packet_socket *packet_of(const struct task_file *file)
{
    return file && file->kind == TASK_FILE_KIND_PACKET ? (void *)(uintptr_t)file->aux : NULL;
}

/** @copydoc task_packet_namespace */
struct net_namespace *task_packet_namespace(const struct task_file *file)
{
    const struct packet_socket *s = packet_of(file);
    return s ? s->net_ns : NULL;
}

static uint32_t initial_ping_groups[2] = {1, 0};

void net_ping_group_get(struct net_namespace *ns, uint32_t groups[2])
{
    static const uint32_t disabled[2] = {1, 0};
    const uint32_t *range = ns ? (ns->ping_groups_set ? ns->ping_group_range : disabled)
                               : initial_ping_groups;
    __builtin_memcpy(groups, range, sizeof(initial_ping_groups));
}

void net_ping_group_set(struct net_namespace *ns, const uint32_t groups[2])
{
    uint32_t *range = ns ? ns->ping_group_range : initial_ping_groups;
    if (ns) ns->ping_groups_set = true;
    __builtin_memcpy(range, groups, sizeof(initial_ping_groups));
}

static bool ping_group_allowed(const struct task *task)
{
    uint32_t range[2];
    net_ping_group_get(task->net_ns, range);
    if (task->egid >= range[0] && task->egid <= range[1]) return true;
    if (!task->groups) return false;
    for (int i = 0; i < task->groups->ngroups; ++i)
        if (task->groups->gid[i].val >= range[0] && task->groups->gid[i].val <= range[1])
            return true;
    return false;
}

static bool ping_id_busy(const struct packet_socket *s, uint16_t id)
{
    for (unsigned i = 0; i < PACKET_LIMIT; ++i)
        if (sockets[i] && sockets[i] != s && sockets[i]->net_ns == s->net_ns &&
            sockets[i]->domain == s->domain && sockets[i]->type == SOCK_DGRAM &&
            sockets[i]->ping_id == id) return true;
    return false;
}

static uint16_t packet_checksum(const void *bytes, uint32_t length)
{
    const uint8_t *data = bytes;
    uint32_t sum = 0;
    for (uint32_t i = 0; i + 1 < length; i += 2)
        sum += ((uint32_t)data[i] << 8) | data[i + 1];
    if (length & 1) sum += (uint32_t)data[length - 1] << 8;
    while (sum >> 16) sum = (sum & 65535u) + (sum >> 16);
    return (uint16_t)~sum;
}

/** @brief Queue bounded copies for sockets in the ingress network.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param ifindex Interface index within the ingress network.
 * @param input Ethernet frame under the execution lock.
 * @param length Complete frame length.
 */
void net_packet_input_on(struct net_namespace *ns, uint32_t ifindex, const void *input, uint32_t length)
{
    if (length < 14 || length > 65549) return;
    const uint8_t *frame = input;
    uint16_t protocol;
    __builtin_memcpy(&protocol, frame + 12, 2);
    if (!packet_multicast_admitted(ns, ifindex, frame, protocol)) return;
    for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
        struct packet_socket *s = sockets[i];
        if (!s || s->net_ns != ns || s->queued >= PACKET_QUEUE_LIMIT ||
            (s->ifindex && (uint32_t)s->ifindex != ifindex)) continue;
        uint32_t offset = s->domain == AF_PACKET && s->type == SOCK_RAW ? 0 : 14;
        uint32_t size = length - offset;
        uint32_t source = 0, destination = 0;
        if (s->domain == AF_PACKET) {
            if (!s->protocol || (s->protocol != (int)__builtin_bswap16(3) && s->protocol != protocol)) continue;
        } else {
            if (s->domain != AF_INET) continue;
            if (protocol != __builtin_bswap16(0x0800) || length < 34 || frame[14] >> 4 != 4 ||
                frame[23] != s->protocol) continue;
            uint32_t ihl = (frame[14] & 15u) * 4;
            uint32_t total = ((uint32_t)frame[16] << 8) | frame[17];
            if (ihl < 20 || total < ihl || total > length - 14) continue;
            __builtin_memcpy(&source, frame + 26, 4);
            __builtin_memcpy(&destination, frame + 30, 4);
            if ((s->local_ip && s->local_ip != destination) || (s->remote_ip && s->remote_ip != source)) continue;
            size = total;
            if (s->type == SOCK_DGRAM) {
                const uint8_t *icmp = frame + offset + ihl;
                uint16_t id = total >= ihl + 8 ? ((uint16_t)icmp[4] << 8) | icmp[5] : 0;
                if (total < ihl + 8 || icmp[0] || icmp[1] || id != s->ping_id ||
                    (frame[20] & 0x3f) || frame[21] || packet_checksum(frame + offset, ihl) ||
                    packet_checksum(icmp, total - ihl)) continue;
                offset += ihl;
                size -= ihl;
            }
        }
        uint32_t admitted = socket_filter_run(s->filter, frame + offset, size);
        if (s->filter && !admitted) continue;
        struct packet_message *m = kernel_malloc(sizeof(*m) + admitted);
        if (!m) continue;
        *m = (struct packet_message){.length = admitted, .original_length = size,
            .link = {.sll_family = AF_PACKET, .sll_protocol = protocol, .sll_ifindex = (int)ifindex,
                .sll_hatype = 1, .sll_halen = 6,
                .sll_pkttype = frame[0] == 255 ? PACKET_BROADCAST : frame[0] & 1 ? PACKET_MULTICAST : PACKET_HOST},
            .ip = {.sin_family = AF_INET, .sin_addr.s_addr = source}};
        __builtin_memcpy(m->link.sll_addr, frame + 6, 6);
        __builtin_memcpy(m->data, frame + offset, admitted);
        packet_timestamp(s, m);
        if (s->tail) s->tail->next = m;
        else s->head = m;
        s->tail = m;
        ++s->queued;
        kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_PACKET,
                                        (uintptr_t)s, POLLIN);
        kernel_poll_readiness_notify();
    }
}

/** @brief Queue a validated IPv6 upper-layer message for matching raw sockets.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param source Peer address. @param destination Local address. @param protocol Next header.
 * @param data Borrowed upper-layer bytes. @param length Byte count. @param ifindex Interface.
 * @param hops Received hop limit. */
void net_raw6_input(struct net_namespace *ns, const struct in6_addr *source, const struct in6_addr *destination,
                    uint8_t protocol, const void *data, uint32_t length,
                    uint32_t ifindex, uint8_t hops)
{
    if (length > 65535) return;
    for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
        struct packet_socket *s = sockets[i];
        if (!s || s->net_ns != ns || s->domain != AF_INET6 || s->protocol != protocol || s->queued >= PACKET_QUEUE_LIMIT ||
            (s->ifindex && (uint32_t)s->ifindex != ifindex) || (s->scope6 && s->scope6 != ifindex) ||
            (!packet6_any(&s->local6) && __builtin_memcmp(&s->local6, destination, sizeof(*destination))) ||
            (s->connected6 && __builtin_memcmp(&s->remote6, source, sizeof(*source)))) continue;
        if (s->type == SOCK_DGRAM && (length < 8 || ((const uint8_t *)data)[0] != 129 ||
            (((uint16_t)((const uint8_t *)data)[4] << 8) | ((const uint8_t *)data)[5]) != s->ping_id)) continue;
        if (protocol == IPPROTO_ICMPV6 && length &&
            (s->icmp6_filter[((const uint8_t *)data)[0] >> 5] & (1u << (((const uint8_t *)data)[0] & 31)))) continue;
        if (destination->s6_addr[0] == 0xff) {
            static const struct in6_addr all_nodes = {.s6_addr = {0xff,0x02,0,0,0,0,0,0,0,0,0,0,0,0,0,1}};
            bool joined = !__builtin_memcmp(destination, &all_nodes, sizeof(all_nodes));
            for (unsigned g = 0; g < 16; ++g)
                if (s->groups[g].used && s->groups[g].ifindex == ifindex &&
                    !__builtin_memcmp(&s->groups[g].address, destination, sizeof(*destination))) joined = true;
            if (!joined) continue;
        }
        uint32_t admitted = socket_filter_run(s->filter, data, length);
        if (s->filter && !admitted) continue;
        struct packet_message *m = kernel_malloc(sizeof(*m) + admitted);
        if (!m) continue;
        *m = (struct packet_message){.length = admitted, .original_length = length, .destination6 = *destination,
            .ifindex = ifindex, .hops = hops, .ip6 = {.sin6_family = AF_INET6, .sin6_addr = *source,
                .sin6_scope_id = source->s6_addr[0] == 0xfe && (source->s6_addr[1] & 0xc0) == 0x80 ? ifindex : 0}};
        __builtin_memcpy(m->data, data, admitted);
        packet_timestamp(s, m);
        if (s->tail) s->tail->next = m; else s->head = m;
        s->tail = m; ++s->queued;
        kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_PACKET,
                                        (uintptr_t)s, POLLIN);
        kernel_poll_readiness_notify();
    }
}

/** @brief Import the full native IPv6 address before socket side effects.
 * @param pointer User sockaddr. @param length Supplied size. @param out Kernel copy.
 * @return Zero or negative errno. */
static int packet6_import(uint64_t pointer, uint32_t length, struct sockaddr_in6 *out)
{
    if ((int32_t)length < 0 || length < sizeof(*out)) return -LINUX_EINVAL;
    int ret = socket_user_prepare(sched_current_task(), pointer, sizeof(*out), false);
    if (ret) return ret;
    if (!user_range_ok(pointer, sizeof(*out))) return -LINUX_EFAULT;
    __builtin_memcpy(out, (void *)(uintptr_t)pointer, sizeof(*out));
    return out->sin6_family == AF_INET6 ? 0 : -LINUX_EAFNOSUPPORT;
}

/** @brief Send raw IPv6 through the socket's retained network.
 * @param s Socket owning its creation network. @param data Borrowed bytes. @param length Byte count.
 * @param address Optional user sockaddr. @param address_length Supplied sockaddr length.
 * @return Accepted bytes or negative errno. */
static int packet6_send(struct packet_socket *s, const void *data, uint32_t length,
                        uint64_t address, uint32_t address_length)
{
    struct sockaddr_in6 to = {.sin6_family = AF_INET6, .sin6_addr = s->remote6,
                               .sin6_scope_id = s->remote_scope6};
    if (address) { int ret = packet6_import(address, address_length, &to); if (ret) return ret; }
    else if (!s->connected6) return -LINUX_EDESTADDRREQ;
    if (length > 65535) return -LINUX_EMSGSIZE;
    if (to.sin6_scope_id && s->ifindex && to.sin6_scope_id != (uint32_t)s->ifindex)
        return -LINUX_EINVAL;
    uint32_t scope = to.sin6_scope_id ? to.sin6_scope_id : (uint32_t)s->ifindex;
    if (!scope && to.sin6_addr.s6_addr[0] == 0xff) scope = s->multicast_if;
    struct net_ipv6_path path;
    int ret = net_ipv6_route(s->net_ns, &to.sin6_addr, scope, &s->local6, &path);
    if (ret < 0) return ret;
    uint8_t *copy = kernel_malloc(length ? length : 1);
    if (!copy) return -LINUX_ENOMEM;
    if (length) __builtin_memcpy(copy, data, length);
    if (s->type == SOCK_DGRAM) {
        if (length < 8 || copy[0] != 128 || copy[1] != 0) { kernel_free(copy); return -LINUX_EINVAL; }
        copy[4] = (uint8_t)(s->ping_id >> 8); copy[5] = (uint8_t)s->ping_id;
    }
    int offset = s->type == SOCK_DGRAM ? 2 : s->checksum_offset;
    if (offset >= 0) {
        if ((uint32_t)offset + 2 > length) { kernel_free(copy); return -LINUX_EINVAL; }
        copy[offset] = copy[offset + 1] = 0;
        uint16_t checksum = net_ipv6_checksum(&path.source, &path.destination, (uint8_t)s->protocol, copy, length);
        copy[offset] = (uint8_t)(checksum >> 8); copy[offset + 1] = (uint8_t)checksum;
    }
    int hops = to.sin6_addr.s6_addr[0] == 0xff ? s->multicast_hops : s->unicast_hops;
    ret = net_ipv6_output(s->net_ns, &path, (uint8_t)s->protocol, copy, length, hops, to.sin6_flowinfo,
                          s->dont_fragment || s->mtu_discover == IPV6_PMTUDISC_DO, s->multicast_loop);
    kernel_free(copy);
    return ret < 0 ? ret : (int)length;
}

/** @brief Send a complete packet using the OFD's retained network.
 * @param file Pinned socket description.
 * @param data Validated packet payload.
 * @param length Payload bytes.
 * @param flags Linux message flags.
 * @param address Optional user sockaddr.
 * @param address_length Size of sockaddr.
 * @return Bytes accepted or negative errno.
 */
int task_packet_send(struct task_file *file, const void *data, uint32_t length,
                     uint32_t flags, uint64_t address, uint32_t address_length)
{
    struct packet_socket *s = packet_of(file);
    if (!s) return -LINUX_EBADF;
    if (s->error) { int error=s->error; s->error=0; return -error; }
    if (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL)) return -LINUX_EOPNOTSUPP;
    if (s->domain == AF_INET6) return packet6_send(s, data, length, address, address_length);
    if (s->domain == AF_INET) {
        uint32_t destination = s->remote_ip;
        if (address) {
            if ((int32_t)address_length < 0 || address_length < sizeof(struct sockaddr_in)) return -LINUX_EINVAL;
            int prep=socket_user_prepare(sched_current_task(),address,sizeof(struct sockaddr_in),false);
            if(prep)return prep;
            if (!user_range_ok(address, sizeof(struct sockaddr_in))) return -LINUX_EFAULT;
            struct sockaddr_in to;
            __builtin_memcpy(&to, (void *)(uintptr_t)address, sizeof(to));
            if (to.sin_family != AF_INET) return -LINUX_EAFNOSUPPORT;
            destination = to.sin_addr.s_addr;
        }
        if (!destination) return -LINUX_EDESTADDRREQ;
        if (destination == UINT32_MAX && !s->broadcast) return -LINUX_EACCES;
        if (s->type == SOCK_DGRAM) {
            if (length < 8) return -LINUX_EINVAL;
            if (length > 1480) return -LINUX_EMSGSIZE;
            const uint8_t *echo = data;
            if (echo[0] != 8 || echo[1]) return -LINUX_EINVAL;
            uint8_t packet[1480];
            __builtin_memcpy(packet, echo, length);
            packet[4] = s->ping_id >> 8;
            packet[5] = s->ping_id & 255u;
            packet[2] = packet[3] = 0;
            uint16_t checksum = packet_checksum(packet, length);
            packet[2] = checksum >> 8;
            packet[3] = checksum & 255u;
            return net_ipv4_send_raw_on(s->net_ns, (uint32_t)s->ifindex,
                __builtin_bswap32(destination), __builtin_bswap32(s->local_ip),
                IPPROTO_ICMP, false, packet, length);
        }
        return net_ipv4_send_raw_on(s->net_ns, (uint32_t)s->ifindex, __builtin_bswap32(destination), __builtin_bswap32(s->local_ip),
            (uint8_t)s->protocol, s->hdrincl, data, length);
    }
    struct sockaddr_ll to = {.sll_family = AF_PACKET, .sll_protocol = (uint16_t)s->protocol, .sll_ifindex = s->ifindex};
    if (address) {
        if ((int32_t)address_length < 0 || address_length < sizeof(to)) return -LINUX_EINVAL;
        int prep=socket_user_prepare(sched_current_task(),address,sizeof(to),false);
        if(prep)return prep;
        if (!user_range_ok(address, sizeof(to))) return -LINUX_EFAULT;
        __builtin_memcpy(&to, (void *)(uintptr_t)address, sizeof(to));
        if (to.sll_family != AF_PACKET) return -LINUX_EINVAL;
    }
    if (to.sll_ifindex <= 0 || !net_interface_exists(s->net_ns, (uint32_t)to.sll_ifindex)) return -LINUX_ENXIO;
    if (to.sll_ifindex == NET_IF_LOOPBACK) return -LINUX_EOPNOTSUPP;
    uint32_t ifindex = (uint32_t)to.sll_ifindex;
    if (!net_interface_is_up(s->net_ns, ifindex)) return -LINUX_ENETDOWN;
    uint32_t mtu = net_interface_mtu(net_interface_get(s->net_ns, ifindex));
    if (s->type == SOCK_RAW) {
        if (length < 14) return -LINUX_EINVAL;
        if (length > mtu + 14) return -LINUX_EMSGSIZE;
        int rc = net_interface_transmit(s->net_ns, ifindex, data, length);
        return rc < 0 ? rc : (int)length;
    }
    if (length > mtu) return -LINUX_EMSGSIZE;
    if (to.sll_halen < 6 || to.sll_halen > 8) return -LINUX_EINVAL;
    uint32_t total = length + 14;
    uint8_t *frame = kernel_malloc(total);
    if (!frame) return -LINUX_ENOMEM;
    __builtin_memcpy(frame, to.sll_addr, 6);
    __builtin_memcpy(frame + 6, net_interface_mac(s->net_ns, ifindex), 6);
    __builtin_memcpy(frame + 12, &to.sll_protocol, 2);
    __builtin_memcpy(frame + 14, data, length);
    int ret = net_interface_transmit(s->net_ns, ifindex, frame, total);
    kernel_free(frame);
    return ret < 0 ? ret : (int)length;
}

/** @brief Receive a queued packet or wait interruptibly for ingress.
 * @param file Pinned socket description.
 * @param data Writable payload destination.
 * @param length Payload capacity.
 * @param flags Linux receive flags.
 * @param address Optional user source sockaddr destination.
 * @param address_length User socklen_t pointer.
 * @return Message bytes, negative errno or KERNEL_SYSCALL_BLOCKED.
 * MSG_ERRQUEUE selects the independent IPv6 error queue before pending errno.
 */
static int packet_recv(struct task_file *file, void *data, uint32_t length,
                       uint32_t flags, uint64_t address, uint64_t address_length,
                       void *staged_source,uint32_t *staged_length,struct net_udp_rx_info *info)
{
    struct packet_socket *s = packet_of(file);
    if (!s) return -LINUX_EBADF;
    if (flags & ~(MSG_DONTWAIT | MSG_PEEK | MSG_TRUNC | MSG_WAITALL |
                  (s->domain == AF_INET6 ? MSG_ERRQUEUE : 0))) return -LINUX_EOPNOTSUPP;
    if (flags & MSG_ERRQUEUE)
        return packet_error_recv(s, data, length, flags, address, address_length,
                                  staged_source, staged_length, info);
    if (s->error) { int error=s->error; s->error=0; return -error; }
    net_poll_packets();
    if (!s->head) {
        if ((file->flags & RELIEFOS_O_NONBLOCK) || (flags & MSG_DONTWAIT)) return -LINUX_EAGAIN;
        struct task *task = sched_current_task();
        uint64_t now = time_ticks();
        if (!task->socket_io_deadline) {
            task->socket_io_timed = s->timeout_immediate || s->timeout != 0;
            task->socket_io_deadline = s->timeout_immediate ? now :
                !s->timeout || UINT64_MAX - now < s->timeout ? UINT64_MAX : now + s->timeout;
        }
        if (now >= task->socket_io_deadline) return -LINUX_EAGAIN;
        sched_sleep_current_until(now + 1);
        return KERNEL_SYSCALL_BLOCKED;
    }
    struct packet_message *m = s->head;
    packet_timestamp(s, m);
    if(staged_source && staged_length) {
        const void *source=s->domain==AF_PACKET ? (const void *)&m->link :
                           s->domain==AF_INET6 ? (const void *)&m->ip6 : (const void *)&m->ip;
        *staged_length=s->domain==AF_PACKET ? sizeof(m->link) :
                       s->domain==AF_INET6 ? sizeof(m->ip6) : sizeof(m->ip);
        __builtin_memcpy(staged_source,source,*staged_length);
    }
    if (address) {
        uint32_t capacity;
        int prep=socket_user_length(sched_current_task(),address_length,&capacity);
        if(prep)return prep;
        if ((int32_t)capacity < 0) return -LINUX_EINVAL;
        const void *source = s->domain == AF_PACKET ? (void *)&m->link :
                             s->domain == AF_INET6 ? (void *)&m->ip6 : (void *)&m->ip;
        uint32_t size = s->domain == AF_PACKET ? sizeof(m->link) :
                        s->domain == AF_INET6 ? sizeof(m->ip6) : sizeof(m->ip);
        uint32_t copied = capacity < size ? capacity : size;
        prep=socket_user_prepare(sched_current_task(),address,copied,true);if(prep)return prep;
        if (copied && !user_range_writable(address, copied)) return -LINUX_EFAULT;
        if (copied) __builtin_memcpy((void *)(uintptr_t)address, source, copied);
        *(uint32_t *)(uintptr_t)address_length = size;
    }
    if (info) *info = (struct net_udp_rx_info){.destination=m->destination6,.ifindex=m->ifindex,
        .hops=m->hops,.pktinfo=s->domain==AF_INET6 && s->recv_pktinfo,
        .hoplimit=s->domain==AF_INET6 && s->recv_hoplimit,
        .old_hoplimit=s->domain==AF_INET6 && s->recv_old_hoplimit,
        .timestamp_option=m->timestamp_valid ? s->timestamp_option : 0, .timestamp=m->timestamp,
        .packet_auxdata=s->domain==AF_PACKET && s->auxdata,
        .auxdata={.tp_status=TP_STATUS_USER, .tp_len=m->original_length, .tp_snaplen=m->length,
            .tp_net=s->domain==AF_PACKET && s->type==SOCK_RAW ? 14 : 0}};
    uint32_t copied = length < m->length ? length : m->length;
    if (copied) __builtin_memcpy(data, m->data, copied);
    int result = flags & MSG_TRUNC ? (int)m->length : (int)copied;
    if (!(flags & MSG_PEEK)) {
        s->head = m->next;
        if (!s->head) s->tail = NULL;
        --s->queued;
        kernel_free(m);
    }
    return result;
}

/** @brief Receive one packet or IPv6 error with validated user address outputs.
 * @param file Pinned OFD. @param data Validated writable payload destination.
 * @param length Capacity. @param flags External Linux receive flags.
 * @param address Optional user sockaddr. @param address_length User socklen pointer.
 * @return Bytes, errno or blocked sentinel. MSG_ERRQUEUE consumes one error
 * even with MSG_PEEK. Internal swap probes use task_packet_recv_staged. */
int task_packet_recv(struct task_file *file,void *data,uint32_t length,
                     uint32_t flags,uint64_t address,uint64_t address_length)
{
    if (flags & MSG_ERRQUEUE) flags &= ~MSG_PEEK;
    return packet_recv(file,data,length,flags,address,address_length,NULL,NULL,NULL);
}

/** @brief Determine the native source sockaddr size for a packet endpoint.
 * @param file Pinned packet OFD. @return Native size, or zero for invalid OFD.
 */
uint32_t task_packet_address_size(const struct task_file *file)
{
    const struct packet_socket *s=packet_of(file);
    return !s ? 0 : s->domain==AF_PACKET ? sizeof(struct sockaddr_ll) :
           s->domain==AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
}

/** @brief Receive into owned buffers and copy IPv6 ingress metadata before dequeue.
 * @param file Pinned OFD. @param data Kernel destination. @param length Capacity.
 * @param flags Receive flags. @param source Optional native source output.
 * @param source_length Optional size output. @param info Optional ingress metadata.
 * @return Bytes, errno or the blocked sentinel. External MSG_ERRQUEUE consumes
 * an error even with MSG_PEEK, while the staged internal probe retains it. */
int task_packet_recv_ex(struct task_file *file,void *data,uint32_t length,uint32_t flags,
                        void *source,uint32_t *source_length,struct net_udp_rx_info *info)
{
    if (flags & MSG_ERRQUEUE) flags &= ~MSG_PEEK;
    return packet_recv(file,data,length,flags,0,0,source,source_length,info);
}

#ifdef CONFIG_SWAP
/** @brief Receive packet bytes and source into caller-owned kernel storage.
 * @param file Pinned packet OFD. @param data Kernel destination. @param length
 * Destination capacity. @param flags Native receive flags. @param source Optional
 * kernel sockaddr. @param source_length Receives its size when source is given.
 * @return Byte count, blocking sentinel, or errno. PEEK retains the queue entry.
 */
int task_packet_recv_staged(struct task_file *file,void *data,uint32_t length,
                            uint32_t flags,void *source,uint32_t *source_length)
{ return packet_recv(file,data,length,flags,0,0,source,source_length,NULL); }
#endif

/** @brief Query packet readiness under the execution lock.
 * @param file Pinned socket.
 * @param events Requested readiness bits.
 * @return Readiness bits or POLLNVAL. Queued errors retain POLLERR after SO_ERROR.
 */
short task_packet_poll(struct task_file *file, short events)
{
    struct packet_socket *s = packet_of(file);
    if (!s) return POLLNVAL;
    net_poll_packets();
    return (events & POLLOUT) | (s->head ? events & POLLIN : 0) |
        (s->error || s->errors_head ? POLLERR : 0);
}

/** @brief Query the next datagram length.
 * @param file Pinned socket.
 * @return Length, zero, or EBADF.
 */
int task_packet_available(struct task_file *file)
{
    struct packet_socket *s = packet_of(file);
    return !s ? -LINUX_EBADF : s->head ? (int)s->head->length : 0;
}

/** @brief Remove a final socket, release multicast, data/error queues and network.
 * @param file Owned description under the execution lock.
 */
void task_packet_release(struct task_file *file)
{
    struct packet_socket *s = packet_of(file);
    if (!s) return;
    for (unsigned i = 0; i < PACKET_LIMIT; ++i) if (sockets[i] == s) sockets[i] = NULL;
    for (unsigned i = 0; i < 16; ++i)
        if (s->groups[i].used)
            (void)net_ipv6_multicast_change(s->net_ns, &s->groups[i].address, s->groups[i].ifindex, -1);
    while (s->head) { struct packet_message *m = s->head; s->head = m->next; kernel_free(m); }
    packet_errors_clear(s);
    while (s->memberships) {
        struct packet_membership *m = s->memberships;
        s->memberships = m->next;
        kernel_free(m);
    }
    kernel_free(s->filter);
    net_namespace_put(s->net_ns);
    kernel_free(s);
    file->aux = 0;
}

/** @brief Read or update an IPv6 raw option in the retained creation network.
 * @param s Raw socket owning its network. @param set True for a setter. @param level Native option level.
 * @param option Native option.
 * @param pointer User value. @param length_or_pointer Length or user socklen pointer.
 * @return Zero or negative errno. */
static int packet6_option(struct packet_socket *s, bool set, uint32_t level, uint32_t option,
                          uint64_t pointer, uint64_t length_or_pointer)
{
    struct task *task = sched_current_task();
    uint32_t length = (uint32_t)length_or_pointer;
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
        unsigned slot = 16, empty = 16;
        for (unsigned i = 0; i < 16; ++i) {
            if (!s->groups[i].used && empty == 16) empty = i;
            if (s->groups[i].used && s->groups[i].ifindex == ifindex &&
                !__builtin_memcmp(&s->groups[i].address, &group.ipv6mr_multiaddr, sizeof(group.ipv6mr_multiaddr))) slot = i;
        }
        bool join = option == IPV6_JOIN_GROUP;
        if (join && slot != 16) return -LINUX_EADDRINUSE;
        if (!join && slot == 16) return -LINUX_EADDRNOTAVAIL;
        if (join && empty == 16) return -LINUX_ENOBUFS;
        ret = net_ipv6_multicast_change(s->net_ns, &group.ipv6mr_multiaddr, ifindex, join ? 1 : -1);
        if (ret < 0) return ret;
        if (join) { s->groups[empty].address = group.ipv6mr_multiaddr; s->groups[empty].ifindex = ifindex; s->groups[empty].used = true; }
        else s->groups[slot].used = false;
        return 0;
    }
    int value = 0;
    if (set) {
        if (length < sizeof(value)) return -LINUX_EINVAL;
        int ret = socket_user_prepare(task, pointer, sizeof(value), false); if (ret) return ret;
        if (!user_range_ok(pointer, sizeof(value))) return -LINUX_EFAULT;
        __builtin_memcpy(&value, (void *)(uintptr_t)pointer, sizeof(value));
        switch (option) {
        case IPV6_CHECKSUM:
            if ((s->protocol == IPPROTO_ICMPV6 && level == SOL_IPV6) || (value > 0 && (value & 1))) return -LINUX_EINVAL;
            s->checksum_offset = value < 0 ? -1 : value; break;
        case IPV6_UNICAST_HOPS: if (value < -1 || value > 255) return -LINUX_EINVAL; s->unicast_hops = value; break;
        case IPV6_MULTICAST_HOPS: if (value < -1 || value > 255) return -LINUX_EINVAL; s->multicast_hops = value; break;
        case IPV6_MULTICAST_IF: if (value < 0 || (value && !net_interface_exists(s->net_ns, (uint32_t)value))) return -LINUX_ENODEV; s->multicast_if = (uint32_t)value; break;
        case IPV6_MULTICAST_LOOP: if (value != 0 && value != 1) return -LINUX_EINVAL; s->multicast_loop = value != 0; break;
        case IPV6_RECVPKTINFO: s->recv_pktinfo = value != 0; break;
        case IPV6_RECVERR:
            s->recv_error = value != 0;
            if (!value) packet_errors_clear(s);
            break;
        case IPV6_RECVHOPLIMIT: s->recv_hoplimit = value != 0; break;
        case IPV6_2292HOPLIMIT: s->recv_old_hoplimit = value != 0; break;
        case IPV6_DONTFRAG: s->dont_fragment = value != 0; break;
        case IPV6_MTU_DISCOVER:
            if (value != IPV6_PMTUDISC_DONT && value != IPV6_PMTUDISC_WANT && value != IPV6_PMTUDISC_DO) return -LINUX_EINVAL;
            s->mtu_discover = value; break;
        default: return -LINUX_ENOPROTOOPT;
        }
        return 0;
    }
    switch (option) {
    case IPV6_CHECKSUM: value = s->checksum_offset; break;
    case IPV6_UNICAST_HOPS: value = s->unicast_hops; break;
    case IPV6_MULTICAST_HOPS: value = s->multicast_hops; break;
    case IPV6_MULTICAST_IF: value = (int)s->multicast_if; break;
    case IPV6_MULTICAST_LOOP: value = s->multicast_loop; break;
    case IPV6_RECVPKTINFO: value = s->recv_pktinfo; break;
    case IPV6_RECVERR: value = s->recv_error; break;
    case IPV6_RECVHOPLIMIT: value = s->recv_hoplimit; break;
    case IPV6_2292HOPLIMIT: value = s->recv_old_hoplimit; break;
    case IPV6_DONTFRAG: value = s->dont_fragment; break;
    case IPV6_MTU_DISCOVER: value = s->mtu_discover; break;
    case IPV6_MTU: {
        if (!s->connected6) return -LINUX_ENOTCONN;
        struct net_ipv6_path path;
        int ret = net_ipv6_route(s->net_ns, &s->remote6, s->remote_scope6 ? s->remote_scope6 : (uint32_t)s->ifindex, &s->local6, &path);
        if (ret < 0) return ret;
        value = (int)path.mtu; break;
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

/** @brief Handle raw socket creation, binding and options with Linux-sized arguments.
 * @param number Native syscall number.
 * @param a0 First native argument.
 * @param a1 Second native argument.
 * @param a2 Third native argument.
 * @param a3 Fourth native argument.
 * @param a4 Fifth native argument.
 * @param a5 Sixth native argument.
 * @return Native result or negative errno; unsupported options are not accepted.
 * Creation checks CAP_NET_RAW in the creating network's user owner. Installed
 * OFDs retain that network for address, option and data operations after transfer.
 */
int64_t syscall_packet(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a5;
    struct task *task = sched_current_task();
    if (!task) return -LINUX_ESRCH;
    if (number == __NR_socket) {
        int type = (int)a1 & 15;
        if ((uint32_t)a1 & ~(uint32_t)(15 | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -LINUX_EINVAL;
        bool ping = type == SOCK_DGRAM &&
            ((a0 == AF_INET && a2 == IPPROTO_ICMP) || (a0 == AF_INET6 && a2 == IPPROTO_ICMPV6));
        if (type != SOCK_RAW && !(a0 == AF_PACKET && type == SOCK_DGRAM) && !ping)
            return -LINUX_ESOCKTNOSUPPORT;
        if ((a0 == AF_INET || a0 == AF_INET6) && (!a2 || a2 > 255)) return -LINUX_EPROTONOSUPPORT;
        if (ping) {
            if (!ping_group_allowed(task)) return -LINUX_EACCES;
        } else if (!task_ns_capable(task, task->net_ns ? task->net_ns->user_ns : NULL, CAP_NET_RAW)) {
            return -LINUX_EPERM;
        }
        unsigned index = 0;
        while (index < PACKET_LIMIT && sockets[index]) ++index;
        if (index == PACKET_LIMIT) return -LINUX_ENFILE;
        struct packet_socket *s = kernel_malloc(sizeof(*s));
        if (!s) return -LINUX_ENOMEM;
        struct task_file *file;
        int fd = task_allocate_fd(task, 0, &file);
        if (fd < 0) { kernel_free(s); return fd; }
        *s = (struct packet_socket){.net_ns = net_namespace_get(task->net_ns),
            .domain = (int)a0, .type = type, .protocol = (int)a2,
            .uid = task->euid, .ino = (4ULL << 60) | ++packet_ino,
            .hdrincl = (int)a0 == AF_INET && (int)a2 == 255,
            .checksum_offset = ((int)a0 == AF_INET6 && (int)a2 == IPPROTO_ICMPV6) ? 2 : -1,
            .unicast_hops = -1, .multicast_hops = 1, .mtu_discover = IPV6_PMTUDISC_WANT, .multicast_loop = true};
        if (ping) {
            uint16_t id = (uint16_t)packet_ino;
            while (!id || ping_id_busy(s, id)) ++id;
            s->ping_id = id;
        }
        sockets[index] = s;
        file->flags = TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_SOCKET_INET | RELIEFOS_O_RDWR | (a1 & SOCK_NONBLOCK ? RELIEFOS_O_NONBLOCK : 0);
        file->fd_flags = a1 & SOCK_CLOEXEC ? RELIEFOS_FD_CLOEXEC : 0;
        file->kind = TASK_FILE_KIND_PACKET;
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
    struct packet_socket *s = packet_of(file);
    if (!s) return -LINUX_EBADF;
    if ((number == __NR_setsockopt || number == __NR_getsockopt) &&
        a1 == SOL_SOCKET && (a2 == SO_BINDTODEVICE || a2 == SO_BINDTOIFINDEX)) {
        uint32_t index = (uint32_t)s->ifindex;
        bool set = number == __NR_setsockopt;
        int result = net_interface_device_option(s->net_ns, set, (uint32_t)a2, a3, a4, &index);
        if (!result && set) s->ifindex = (int)index;
        return result;
    }
    if (number == __NR_bind || number == __NR_connect) {
        if (s->domain == AF_PACKET) {
            if (number == __NR_connect) return -LINUX_EOPNOTSUPP;
            if ((int32_t)a2 < 0 || (uint32_t)a2 < sizeof(struct sockaddr_ll)) return -LINUX_EINVAL;
            int prep=socket_user_prepare(task,a1,sizeof(struct sockaddr_ll),false);if(prep)return prep;
            if (!user_range_ok(a1, sizeof(struct sockaddr_ll))) return -LINUX_EFAULT;
            struct sockaddr_ll address;
            __builtin_memcpy(&address, (void *)(uintptr_t)a1, sizeof(address));
            if (address.sll_family != AF_PACKET) return -LINUX_EINVAL;
            if (address.sll_ifindex < 0 || (address.sll_ifindex &&
                !net_interface_exists(s->net_ns, (uint32_t)address.sll_ifindex))) return -LINUX_ENODEV;
            s->ifindex = address.sll_ifindex;
            if (address.sll_protocol) s->protocol = address.sll_protocol;
        } else if (s->domain == AF_INET6) {
            struct sockaddr_in6 address;
            int ret = packet6_import(a1, (uint32_t)a2, &address);
            if (ret < 0) return ret;
            if (number == __NR_bind && !net_ipv6_needs_scope_id(&address.sin6_addr))
                address.sin6_scope_id = 0;
            if (address.sin6_scope_id && !net_interface_exists(s->net_ns, address.sin6_scope_id)) return -LINUX_ENODEV;
            if (address.sin6_scope_id && s->ifindex && address.sin6_scope_id != (uint32_t)s->ifindex)
                return -LINUX_EINVAL;
            if (number == __NR_connect) {
                if (address.sin6_scope_id && s->ifindex && address.sin6_scope_id != (uint32_t)s->ifindex)
                    return -LINUX_EINVAL;
                s->remote6 = address.sin6_addr; s->remote_scope6 = address.sin6_scope_id; s->connected6 = true;
            } else {
                if (s->type == SOCK_DGRAM && address.sin6_port) {
                    uint16_t id = __builtin_bswap16(address.sin6_port);
                    if (ping_id_busy(s, id)) return -LINUX_EADDRINUSE;
                    s->ping_id = id;
                }
                if (!packet6_any(&address.sin6_addr) && address.sin6_addr.s6_addr[0] != 0xff) {
                    struct net_ipv6_address entries[32]; uint32_t count = net_ipv6_addresses(s->net_ns, entries, 32); bool found = false;
                    for (uint32_t i = 0; i < count && i < 32; ++i)
                        if (!__builtin_memcmp(&entries[i].address, &address.sin6_addr, sizeof(address.sin6_addr)) &&
                            !(entries[i].flags & (NET_IPV6_ADDR_TENTATIVE | NET_IPV6_ADDR_DADFAILED)) &&
                            (!address.sin6_scope_id || entries[i].ifindex == address.sin6_scope_id)) found = true;
                    if (!found) return -LINUX_EADDRNOTAVAIL;
                }
                s->local6 = address.sin6_addr; s->scope6 = address.sin6_scope_id; s->bound6 = true;
            }
        } else {
            if ((int32_t)a2 < 0 || (uint32_t)a2 < sizeof(struct sockaddr_in)) return -LINUX_EINVAL;
            int prep=socket_user_prepare(task,a1,sizeof(struct sockaddr_in),false);if(prep)return prep;
            if (!user_range_ok(a1, sizeof(struct sockaddr_in))) return -LINUX_EFAULT;
            struct sockaddr_in address;
            __builtin_memcpy(&address, (void *)(uintptr_t)a1, sizeof(address));
            if (address.sin_family != AF_INET) return -LINUX_EAFNOSUPPORT;
            if (number == __NR_connect) s->remote_ip = address.sin_addr.s_addr;
            else {
                if (address.sin_addr.s_addr && !net_interface_for_ipv4(s->net_ns, __builtin_bswap32(address.sin_addr.s_addr)))
                    return -LINUX_EADDRNOTAVAIL;
                if (s->type == SOCK_DGRAM && address.sin_port) {
                    uint16_t id = __builtin_bswap16(address.sin_port);
                    if (ping_id_busy(s, id)) return -LINUX_EADDRINUSE;
                    s->ping_id = id;
                }
                s->local_ip = address.sin_addr.s_addr;
            }
        }
        return 0;
    }
    if (s->domain == AF_INET && (number == __NR_getsockname || number == __NR_getpeername)) {
        bool peer = number == __NR_getpeername;
        if (peer && !s->remote_ip) return -LINUX_ENOTCONN;
        struct sockaddr_in address = {.sin_family = AF_INET,
            .sin_addr.s_addr = peer ? s->remote_ip : s->local_ip};
        if (!peer) {
            address.sin_port = __builtin_bswap16(s->type == SOCK_DGRAM ? s->ping_id : s->protocol);
            if (!s->local_ip && s->remote_ip) {
                struct net_ipv4_path path;
                if (!net_ipv4_route_lookup(s->net_ns, __builtin_bswap32(s->remote_ip),
                                           0, s->ifindex, &path))
                    address.sin_addr.s_addr = __builtin_bswap32(path.source);
            }
        }
        uint32_t length;
        int rc = socket_user_length(task, a2, &length);
        if (rc) return rc;
        if ((int32_t)length < 0) return -LINUX_EINVAL;
        if (length > sizeof(address)) length = sizeof(address);
        rc = socket_user_prepare(task, a1, length, true);
        if (rc) return rc;
        if (length && !user_range_writable(a1, length)) return -LINUX_EFAULT;
        if (length) __builtin_memcpy((void *)(uintptr_t)a1, &address, length);
        *(uint32_t *)(uintptr_t)a2 = sizeof(address);
        return 0;
    }
    if (s->domain == AF_INET6 && (number == __NR_getsockname || number == __NR_getpeername)) {
        if (number == __NR_getpeername && !s->connected6) return -LINUX_ENOTCONN;
        uint32_t length; int ret = socket_user_length(task, a2, &length); if (ret) return ret;
        if ((int32_t)length < 0) return -LINUX_EINVAL;
        struct sockaddr_in6 address = {.sin6_family = AF_INET6,
            .sin6_addr = number == __NR_getpeername ? s->remote6 : s->local6,
            .sin6_scope_id = number == __NR_getpeername ? s->remote_scope6 : s->scope6};
        if (number == __NR_getsockname && s->type == SOCK_DGRAM) address.sin6_port = __builtin_bswap16(s->ping_id);
        if (number == __NR_getsockname && s->connected6 && packet6_any(&address.sin6_addr)) {
            struct net_ipv6_path path;
            if (!net_ipv6_route(s->net_ns, &s->remote6, s->remote_scope6 ? s->remote_scope6 : (uint32_t)s->ifindex, &s->local6, &path)) address.sin6_addr = path.source;
        }
        if (length > sizeof(address)) length = sizeof(address);
        ret = socket_user_prepare(task, a1, length, true); if (ret) return ret;
        if (length && !user_range_writable(a1, length)) return -LINUX_EFAULT;
        if (length) __builtin_memcpy((void *)(uintptr_t)a1, &address, length);
        *(uint32_t *)(uintptr_t)a2 = sizeof(address);
        return 0;
    }
    if (s->domain == AF_INET6 && (number == __NR_setsockopt || number == __NR_getsockopt)) {
        bool set = number == __NR_setsockopt;
        if (a1 == IPPROTO_ICMPV6) {
            if (s->protocol != IPPROTO_ICMPV6) return -LINUX_EOPNOTSUPP;
            if (a2 != PACKET_ICMP6_FILTER) return -LINUX_ENOPROTOOPT;
            uint32_t length = (uint32_t)a4;
            if (!set) { int ret = socket_user_length(task, a4, &length); if (ret) return ret; }
            if ((int32_t)length < 0) return -LINUX_EINVAL;
            if (length > sizeof(s->icmp6_filter)) length = sizeof(s->icmp6_filter);
            int ret = socket_user_prepare(task, a3, length, !set); if (ret) return ret;
            if (length && !(set ? user_range_ok(a3,length) : user_range_writable(a3,length))) return -LINUX_EFAULT;
            if (length) {
                if (set) __builtin_memcpy(s->icmp6_filter, (void *)(uintptr_t)a3, length);
                else __builtin_memcpy((void *)(uintptr_t)a3, s->icmp6_filter, length);
            }
            if (!set) *(uint32_t *)(uintptr_t)a4 = length;
            return 0;
        }
        if (a1 == SOL_IPV6 || (a1 == PACKET_SOL_RAW && a2 == IPV6_CHECKSUM))
            return packet6_option(s, set, (uint32_t)a1, (uint32_t)a2, a3, a4);
        if (a1 == PACKET_SOL_RAW) return -LINUX_ENOPROTOOPT;
    }
    if (number == __NR_setsockopt && a1 == SOL_SOCKET && a2 == SO_ATTACH_FILTER) {
        struct socket_filter *filter;
        int ret = socket_filter_import(task, a3, a4, &filter);
        if (ret) return ret;
        kernel_free(s->filter);
        s->filter = filter;
        return 0;
    }
    if (number == __NR_setsockopt && a1 == SOL_SOCKET && a2 == SO_DETACH_FILTER) {
        if (!s->filter) return -LINUX_ENOENT;
        kernel_free(s->filter);
        s->filter = NULL;
        return 0;
    }
    if (number == __NR_setsockopt && a1 == SOL_PACKET && s->domain == AF_PACKET &&
        (a2 == PACKET_ADD_MEMBERSHIP || a2 == PACKET_DROP_MEMBERSHIP))
        return packet_membership_change(s, a2 == PACKET_ADD_MEMBERSHIP, a3, a4);
    if ((number == __NR_setsockopt || number == __NR_getsockopt) &&
        ((a1 == SOL_SOCKET && (a2 == SO_TIMESTAMP_OLD || a2 == SO_TIMESTAMP_NEW || a2 == SO_PRIORITY)) ||
         (a1 == SOL_PACKET && s->domain == AF_PACKET && a2 == PACKET_AUXDATA))) {
        bool set = number == __NR_setsockopt;
        uint32_t length = (uint32_t)a4;
        int value;
        if (set) {
            if ((int32_t)length < (int32_t)sizeof(value)) return -LINUX_EINVAL;
            int ret = socket_user_import(task, a3, &value, sizeof(value));
            if (ret) return ret;
            if (a1 == SOL_PACKET) s->auxdata = value != 0;
            else if (a2 == SO_PRIORITY) {
                if ((value < 0 || value > 6) &&
                    !task_ns_capable(task, s->net_ns ? s->net_ns->user_ns : NULL, CAP_NET_RAW) &&
                    !task_ns_capable(task, s->net_ns ? s->net_ns->user_ns : NULL, CAP_NET_ADMIN))
                    return -LINUX_EPERM;
                s->priority = value;
            } else s->timestamp_option = value ? (uint32_t)a2 : 0;
            return 0;
        }
        int ret = socket_user_length(task, a4, &length);
        if (ret) return ret;
        if ((int32_t)length < 0) return -LINUX_EINVAL;
        if (length > sizeof(value)) length = sizeof(value);
        value = a1 == SOL_PACKET ? s->auxdata : a2 == SO_PRIORITY ? s->priority : s->timestamp_option == a2;
        ret = socket_user_prepare(task, a3, length, true);
        if (ret) return ret;
        if (length && !user_range_writable(a3, length)) return -LINUX_EFAULT;
        if (length) __builtin_memcpy((void *)(uintptr_t)a3, &value, length);
        *(uint32_t *)(uintptr_t)a4 = length;
        return 0;
    }
    if (number == __NR_getsockopt && a1 == SOL_SOCKET) {
        if (a2 == SO_RCVTIMEO || a2 == SO_RCVTIMEO_NEW) {
            int64_t timeout[2] = {(int64_t)(s->timeout / RELIEFNT_TICK_HZ),
                (int64_t)((s->timeout % RELIEFNT_TICK_HZ) * 1000000u / RELIEFNT_TICK_HZ)};
            uint32_t length; int ret = socket_user_length(task, a4, &length); if (ret) return ret;
            if ((int32_t)length < 0) return -LINUX_EINVAL;
            if (length > sizeof(timeout)) length = sizeof(timeout);
            ret = socket_user_prepare(task, a3, length, true); if (ret) return ret;
            if (length && !user_range_writable(a3, length)) return -LINUX_EFAULT;
            if (length) __builtin_memcpy((void *)(uintptr_t)a3, timeout, length);
            *(uint32_t *)(uintptr_t)a4 = length;
            return 0;
        }
        int value;
        if (a2 == SO_TYPE) value = s->type;
        else if (a2 == SO_DOMAIN) value = s->domain;
        else if (a2 == SO_PROTOCOL) value = s->protocol;
        else if (a2 == SO_ERROR) value = s->error;
        else return -LINUX_ENOPROTOOPT;
        uint32_t length; int ret = socket_user_length(task, a4, &length); if (ret) return ret;
        if ((int32_t)length < 0) return -LINUX_EINVAL;
        if (length > sizeof(value)) length = sizeof(value);
        ret = socket_user_prepare(task, a3, length, true); if (ret) return ret;
        if (length && !user_range_writable(a3, length)) return -LINUX_EFAULT;
        if (length) __builtin_memcpy((void *)(uintptr_t)a3, &value, length);
        *(uint32_t *)(uintptr_t)a4 = length;
        if (a2 == SO_ERROR) s->error = 0;
        return 0;
    }
    if (number == __NR_setsockopt) {
        if ((int)a1 == SOL_SOCKET && ((int)a2 == SO_RCVTIMEO || (int)a2 == SO_RCVTIMEO_NEW)) {
            int64_t timeout[2];
            if ((uint32_t)a4 < sizeof(timeout)) return -LINUX_EINVAL;
            int prep=socket_user_prepare(task,a3,sizeof(timeout),false);if(prep)return prep;
            if (!user_range_ok(a3, sizeof(timeout))) return -LINUX_EFAULT;
            __builtin_memcpy(timeout, (void *)(uintptr_t)a3, sizeof(timeout));
            if (timeout[1] < 0 || timeout[1] >= 1000000) return -LINUX_EDOM;
            if (timeout[0] < 0) { s->timeout = 0; s->timeout_immediate = true; }
            else {
                s->timeout_immediate = false;
                if ((uint64_t)timeout[0] > (UINT64_MAX - RELIEFNT_TICK_HZ) / RELIEFNT_TICK_HZ) s->timeout = UINT64_MAX;
                else s->timeout = (uint64_t)timeout[0] * RELIEFNT_TICK_HZ +
                                  ((uint64_t)timeout[1] * RELIEFNT_TICK_HZ + 999999) / 1000000;
            }
            return 0;
        }
        if (!((int)a1 == SOL_SOCKET && (int)a2 == 6) &&
            !((int)a1 == 0 && (int)a2 == 3 && s->domain == AF_INET && s->type == SOCK_RAW)) return -LINUX_ENOPROTOOPT;
        if ((uint32_t)a4 < 4) return -LINUX_EINVAL;
        int prep=socket_user_prepare(task,a3,4,false);if(prep)return prep;
        if (!user_range_ok(a3, 4)) return -LINUX_EFAULT;
        bool value = *(int *)(uintptr_t)a3 != 0;
        if ((int)a1 == SOL_SOCKET) s->broadcast = value;
        else s->hdrincl = value;
        return 0;
    }
    return -LINUX_EOPNOTSUPP;
}

/** @copydoc net_ipv6_socket_extended_error_on */
void net_ipv6_socket_extended_error_on(struct net_namespace *ns, uint32_t ifindex,
    const uint8_t *packet, uint32_t length, const struct sock_extended_err *error,
    const struct sockaddr_storage *offender)
{
    if (!packet || !error || !error->ee_errno || length < 40 || packet[0] >> 4 != 6) return;
    uint32_t total = 40u + ((uint32_t)packet[4] << 8) + packet[5];
    if (length > total) length = total;
    struct in6_addr source, destination;
    __builtin_memcpy(&source, packet + 8, 16); __builtin_memcpy(&destination, packet + 24, 16);
    uint8_t protocol = packet[6];
    if ((protocol == 6 || protocol == 17) && length >= 48) {
        uint16_t source_port = ((uint16_t)packet[40] << 8) | packet[41];
        uint16_t destination_port = ((uint16_t)packet[42] << 8) | packet[43];
        if (protocol == 6) net_tcp6_error_on(ns, ifindex, &source, &destination,
            source_port, destination_port, (int)error->ee_errno, error->ee_info);
        else net_udp_error_input(ns, ifindex, packet, length, error, offender);
    }
    for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
        struct packet_socket *s = sockets[i];
        if (!s || s->net_ns != ns || s->domain != AF_INET6 || s->protocol != protocol ||
            (ifindex && ((s->ifindex && (uint32_t)s->ifindex != ifindex) ||
                         (s->scope6 && s->scope6 != ifindex) ||
                         (s->remote_scope6 && s->remote_scope6 != ifindex))) ||
            (!packet6_any(&s->local6) && __builtin_memcmp(&s->local6, &source, sizeof(source))) ||
            (s->connected6 && __builtin_memcmp(&s->remote6, &destination, sizeof(destination)))) continue;
        if (s->type == SOCK_DGRAM && (length < 48 || packet[40] != 128 || packet[41] ||
            (((uint16_t)packet[44] << 8) | packet[45]) != s->ping_id)) continue;
        s->error = (int)error->ee_errno;
        kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_PACKET,
                                        (uintptr_t)s, POLLERR);
        if (!s->recv_error || s->errors_queued == PACKET_QUEUE_LIMIT) continue;
        uint32_t payload_length = length - 40;
        struct packet_error *record = kernel_malloc(sizeof(*record) + payload_length);
        if (!record) continue;
        *record = (struct packet_error){.info.error = *error, .length = payload_length,
            .destination = {.sin6_family = AF_INET6, .sin6_addr = destination,
                .sin6_scope_id = net_ipv6_needs_scope_id(&destination) ? ifindex : 0}};
        if (offender) record->info.offender = *offender;
        if (payload_length) __builtin_memcpy(record->data, packet + 40, payload_length);
        if (s->errors_tail) s->errors_tail->next = record;
        else s->errors_head = record;
        s->errors_tail = record;
        ++s->errors_queued;
    }
    kernel_poll_readiness_notify();
}

/** @copydoc net_ipv6_socket_error_on */
void net_ipv6_socket_error_on(struct net_namespace *ns, uint32_t ifindex,
    const uint8_t *packet, uint32_t length, int error, uint32_t mtu)
{
    struct sock_extended_err extended = {.ee_errno = (uint32_t)error,
        .ee_origin = SO_EE_ORIGIN_LOCAL, .ee_info = mtu};
    net_ipv6_socket_extended_error_on(ns, ifindex, packet, length, &extended, NULL);
}

/** @brief Render one network's raw IPv6 endpoints and receive queue sizes.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param stream Caller-owned proc output. */
static void net_raw6_proc_emit(struct net_namespace *ns, struct text_stream *stream)
{
    text_string(stream,"  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    unsigned index = 0;
    for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
        struct packet_socket *s = sockets[i];
        if (!s || s->net_ns != ns || s->domain != AF_INET6) continue;
        uint64_t queued = 0; for (struct packet_message *m = s->head; m; m = m->next) queued += m->length;
        text_unsigned(stream,index++); text_string(stream,": ");
        for (unsigned j = 0; j < 16; j += 4) { uint32_t word; __builtin_memcpy(&word,s->local6.s6_addr+j,4); text_hex(stream,word,8); }
        text_string(stream,":"); text_hex(stream,(uint32_t)s->protocol,4); text_string(stream," ");
        for (unsigned j = 0; j < 16; j += 4) { uint32_t word; __builtin_memcpy(&word,s->remote6.s6_addr+j,4); text_hex(stream,word,8); }
        text_string(stream,":0000 07 00000000:"); text_hex(stream,queued,8);
        text_string(stream," 00:00000000 00000000 "); text_unsigned(stream,s->uid);
        text_string(stream," 0 "); text_unsigned(stream,s->ino); text_string(stream,"\n");
    }
}

/** @copydoc net_ipv6_transport_proc_emit_on */
void net_ipv6_transport_proc_emit_on(struct net_namespace *ns, struct text_stream *stream, const char *leaf)
{
    if (!__builtin_strcmp(leaf,"tcp6")) net_tcp6_proc_emit(ns, stream);
    else if (!__builtin_strcmp(leaf,"udp6")) net_udp6_proc_emit(ns, stream);
    else if (!__builtin_strcmp(leaf,"raw6")) net_raw6_proc_emit(ns, stream);
}

/** @copydoc net_ipv6_transport_proc_emit */
void net_ipv6_transport_proc_emit(struct text_stream *stream, const char *leaf)
{
    net_ipv6_transport_proc_emit_on(NULL, stream, leaf);
}

/** @brief Deliver a frame for the primary compatibility interface.
 * @param input Borrowed Ethernet frame. @param length Complete frame length. */
void net_packet_input(const void *input, uint32_t length)
{
    net_packet_input_on(NULL, netdev_next(0), input, length);
}

/** @brief Forward a compatibility ICMPv6 error without a link filter.
 * @param packet Quote. @param length Bytes. @param error Errno. @param mtu MTU. */
void net_ipv6_socket_error(const uint8_t *packet, uint32_t length, int error, uint32_t mtu)
{
    net_ipv6_socket_error_on(NULL, 0, packet, length, error, mtu);
}
/** @brief Wake initial-network raw endpoints bound to a removed physical NIC.
 * @param ifindex Removed interface index. */
void net_packet_device_detached(uint32_t ifindex)
{
    for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
        struct packet_socket *socket = sockets[i];
        if (socket && !socket->net_ns) {
            struct packet_membership **link = &socket->memberships;
            while (*link) {
                struct packet_membership *m = *link;
                if ((uint32_t)m->request.mr_ifindex == ifindex) {
                    *link = m->next;
                    kernel_free(m);
                } else link = &m->next;
            }
        }
        if (socket && !socket->net_ns && ((uint32_t)socket->ifindex == ifindex || socket->scope6 == ifindex ||
                       socket->remote_scope6 == ifindex)) {
            socket->error = LINUX_ENETDOWN;
            kernel_poll_source_notify_epoll(KERNEL_POLL_SOURCE_PACKET,
                                            (uintptr_t)socket, POLLERR);
        }
    }
    kernel_poll_readiness_notify();
}
