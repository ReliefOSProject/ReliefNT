#include "../internal.h"

/**
 * @brief Admit local, broadcast and multicast IPv4 for transport-level filtering.
 * @param dst_ip Host-order IPv4 destination.
 * @return Nonzero for a receivable destination.
 */
static int net_ip_for_us(struct net_namespace *ns, uint32_t dst_ip);

static uint16_t net_packet_ip_id;

/** @brief Translate a checked IPv4 ICMP error to its Linux socket errno.
 * @param type ICMP message type. @param code ICMP message code.
 * @return Positive errno, or zero for a message outside the supported error set. */
static int net_icmp_errno(uint8_t type, uint8_t code)
{
    static const int unreachable[] = {
        LINUX_ENETUNREACH, LINUX_EHOSTUNREACH, LINUX_ENOPROTOOPT, LINUX_ECONNREFUSED,
        LINUX_EMSGSIZE, LINUX_EOPNOTSUPP, LINUX_ENETUNREACH, LINUX_EHOSTDOWN,
        LINUX_ENONET, LINUX_ENETUNREACH, LINUX_EHOSTUNREACH, LINUX_ENETUNREACH,
        LINUX_EHOSTUNREACH, LINUX_EACCES, LINUX_EHOSTUNREACH, LINUX_EHOSTUNREACH
    };
    if (type == 3 && code < sizeof(unreachable) / sizeof(unreachable[0]))
        return unreachable[code];
    if (type == 11 && code <= 1) return LINUX_EHOSTUNREACH;
    if (type == 12 && code <= 2) return LINUX_EPROTO;
    return 0;
}
/**
 * @brief Admit local, broadcast and multicast IPv4 for transport-level filtering.
 * @param dst_ip Host-order IPv4 destination.
 * @return Nonzero for a receivable destination.
 */
static int net_ip_for_us(struct net_namespace *ns, uint32_t dst_ip)
{
    return net_interface_for_ipv4(ns, dst_ip) != 0 ||
           (dst_ip & 0xf0000000u) == 0xe0000000u ||
           dst_ip == 0xffffffffu ||
           dst_ip == 0;
}

/**
 * @brief Validate and dispatch an IPv4 Ethernet frame under network execution ownership.
 * @param ifindex Receiving interface in the initial network.
 * @param frame Borrowed complete Ethernet frame, including its source MAC.
 * @param len Available frame bytes.
 * @param ping_wait Optional legacy ICMP waiter.
 * @param udp_wait Optional legacy UDP waiter.
 * @param tcp_wait Optional legacy TCP waiter.
 * Valid ICMP errors retain the offender, MTU and original UDP quote for MSG_ERRQUEUE.
 */
void net_handle_ipv4_on(struct net_namespace *ns, uint32_t ifindex, const uint8_t *frame, uint32_t len,
                            struct net_ping_wait *ping_wait,
                            struct net_udp_wait *udp_wait,
                            struct net_tcp_wait *tcp_wait)
{
    const uint8_t *ip;
    const uint8_t *icmp;
    uint32_t ihl;
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t total_len;
    uint16_t icmp_len;
    if (len < 34) {
        return;
    }
    ip = frame + 14;
    if ((ip[0] >> 4) != 4) {
        return;
    }
    ihl = (uint32_t)(ip[0] & 0x0fu) * 4u;
    if (ihl < 20 || len < 14u + ihl) {
        return;
    }
    total_len = net_get_u16(ip + 2);
    if (total_len < ihl || 14u + total_len > len) {
        return;
    }
    /* Fragment reassembly is not implemented; fragments must never be
     * interpreted as independent transport packets. */
    if (net_checksum(ip, ihl) || (net_get_u16(ip + 6) & 0x3fffu)) return;
    dst_ip = net_get_u32(ip + 16);
    if (!net_ip_for_us(ns, dst_ip)) {
        return;
    }
    src_ip = net_get_u32(ip + 12);
    if (ip[9] == IPV4_PROTO_UDP) {
        net_handle_udp_on(ns, ifindex, ip, total_len, ihl, src_ip, udp_wait);
        return;
    }
    if (ip[9] == IPV4_PROTO_TCP) {
        net_handle_tcp_on(ns, ifindex, ip, total_len, ihl, src_ip, frame + 6, tcp_wait);
        return;
    }
    if (ip[9] != IPV4_PROTO_ICMP || total_len < ihl + 8u) {
        return;
    }
    icmp = ip + ihl;
    icmp_len = (uint16_t)(total_len - ihl);
    if (icmp_len < 8 || net_checksum(icmp, icmp_len)) {
        return;
    }
    int error = net_icmp_errno(icmp[0], icmp[1]);
    if (error && icmp_len >= 36) {
        struct sock_extended_err extended = {.ee_errno = (uint32_t)error,
            .ee_origin = SO_EE_ORIGIN_ICMP, .ee_type = icmp[0], .ee_code = icmp[1],
            .ee_info = icmp[0] == 3 && icmp[1] == 4 ? net_get_u16(icmp + 6) : 0};
        struct sockaddr_storage offender = {0};
        struct sockaddr_in from = {.sin_family = AF_INET,
            .sin_addr.s_addr = __builtin_bswap32(src_ip)};
        net_memcpy(&offender, &from, sizeof(from));
        net_udp_error_input(ns, ifindex, icmp + 8, icmp_len - 8, &extended, &offender);
        return;
    }
    if (icmp[0] == ICMP_ECHO_REQUEST && !icmp[1] && src_ip &&
        src_ip != UINT32_MAX && (src_ip >> 28) < 14 &&
        net_interface_for_ipv4(ns, dst_ip) && icmp_len <= 1480) {
        uint8_t reply[1480];
        net_memcpy(reply, icmp, icmp_len);
        reply[0] = ICMP_ECHO_REPLY;
        net_put_u16(reply + 2, 0);
        net_put_u16(reply + 2, net_checksum(reply, icmp_len));
        net_ipv4_send_raw_on(ns, ifindex, src_ip, dst_ip, IPV4_PROTO_ICMP,
                             false, reply, icmp_len);
    }
    if (icmp[0] == ICMP_ECHO_REPLY && ping_wait &&
        (!ping_wait->ifindex || ping_wait->ifindex == ifindex) &&
        src_ip == ping_wait->target_ip &&
        net_get_u16(icmp + 4) == ping_wait->ident &&
        net_get_u16(icmp + 6) == ping_wait->sequence) {
        ping_wait->done = 1;
    }
}

/**
 * @brief Send raw IPv4 using the configured route and Ethernet transport.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param ifindex Bound output interface or zero for route selection.
 * @param destination Host-order destination IPv4 address.
 * @param source Host-order bound source, zero selects the interface address.
 * @param protocol IPv4 protocol used when constructing a header.
 * @param header_included True when data already contains an IPv4 header.
 * @param data Borrowed validated message payload under the execution lock.
 * @param length Payload bytes.
 * @return Bytes accepted or negative errno. No fragmentation is implemented.
 */
int net_ipv4_send_raw_on(struct net_namespace *ns, uint32_t ifindex, uint32_t destination, uint32_t source, uint8_t protocol,
                      bool header_included, const void *data, uint32_t length)
{
    uint32_t header = header_included ? 0 : 20;
    if (length > 1500 - header) return -LINUX_EMSGSIZE;
    if (header_included && (length < 20 || ((const uint8_t *)data)[0] >> 4 != 4)) return -LINUX_EINVAL;
    uint8_t frame[1514] = {0};
    uint8_t *ip = frame + 14;
    struct net_ipv4_path path;
    int route = net_ipv4_route_lookup(ns, destination, source, ifindex, &path);
    if (route < 0) return route;
    ifindex = path.ifindex;
    source = path.source;
    if (header_included) {
        net_memcpy(ip, data, length);
        uint32_t ihl = (ip[0] & 15) * 4;
        if (ihl < 20 || ihl > length) return -LINUX_EINVAL;
        net_put_u16(ip + 2, (uint16_t)length);
        if (!net_get_u32(ip + 12)) net_put_u32(ip + 12, source);
        if (!net_get_u16(ip + 4)) net_put_u16(ip + 4, ++net_packet_ip_id);
        net_put_u16(ip + 10, 0);
        net_put_u16(ip + 10, net_checksum(ip, ihl));
    } else {
        ip[0] = 0x45; ip[8] = 64; ip[9] = protocol;
        net_put_u16(ip + 2, (uint16_t)(length + 20));
        net_put_u16(ip + 4, ++net_packet_ip_id);
        net_put_u32(ip + 12, source); net_put_u32(ip + 16, destination);
        net_put_u16(ip + 10, net_checksum(ip, 20));
        net_memcpy(ip + 20, data, length);
    }
    net_put_u16(frame + 12, ETH_TYPE_IPV4);
    if (path.ifindex == NET_IF_LOOPBACK) {
        net_packet_input_on(ns, ifindex, frame, length + header + 14);
        if (ip[9] == IPV4_PROTO_ICMP)
            net_handle_ipv4_on(ns, ifindex, frame, length + header + 14, NULL, NULL, NULL);
        return (int)length;
    }
    if (destination == UINT32_MAX) net_memcpy(frame, net_broadcast_mac, 6);
    else if (net_resolve_mac_on(ns, ifindex, path.next_hop, 1000, frame) < 0) return -LINUX_EHOSTUNREACH;
    net_memcpy(frame + 6, net_interface_mac(ns, ifindex), 6);
    int ret = net_interface_transmit(ns, ifindex, frame, length + header + 14);
    return ret < 0 ? ret : (int)length;
}

/** @brief Receive IPv4 on the primary compatibility device.
 * @param frame Ethernet packet. @param length Byte count. @param ping Optional waiter.
 * @param udp Optional waiter. @param tcp Optional waiter. */
void net_handle_ipv4(const uint8_t *frame, uint32_t length, struct net_ping_wait *ping,
                      struct net_udp_wait *udp, struct net_tcp_wait *tcp)
{
    net_handle_ipv4_on(NULL, netdev_next(0), frame, length, ping, udp, tcp);
}
/** @brief Send raw IPv4 using normal destination-based routing.
 * @param destination Peer. @param source Optional source. @param protocol Protocol.
 * @param header_included Header present. @param data Payload. @param length Bytes.
 * @return Accepted bytes or negative errno. */
int net_ipv4_send_raw(uint32_t destination, uint32_t source, uint8_t protocol,
                       bool header_included, const void *data, uint32_t length)
{
    return net_ipv4_send_raw_on(NULL, 0, destination, source, protocol, header_included, data, length);
}
