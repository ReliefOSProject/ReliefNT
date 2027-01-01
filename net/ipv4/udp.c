#include "../internal.h"



/** @brief Build a UDP Ethernet frame with explicit IPv4 TOS, TTL and DF state.
 * @param ifindex Ready output link. @param dst_mac Destination MAC.
 * @param src_ip Host-order source. @param dst_ip Peer address.
 * @param src_port Local port. @param dst_port Peer port.
 * @param payload Borrowed bytes. @param payload_len Byte count.
 * @param ttl IPv4 time to live. @param dont_fragment IPv4 DF policy.
 * @param tos Full IPv4 DSCP and ECN byte, covered by the header checksum.
 * @return Driver result or negative errno. Caller holds network execution ownership.
 */
static int udp_send_frame(struct net_namespace *ns, uint32_t ifindex, const uint8_t *dst_mac, uint32_t src_ip,
                           uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                           const uint8_t *payload, uint32_t payload_len,
                           uint8_t ttl, bool dont_fragment, uint8_t tos)
{
    uint8_t frame[NET_FRAME_MAX];
    uint8_t *ip = frame + 14;
    uint8_t *udp = frame + 34;
    uint16_t udp_len;
    uint16_t total_len;
    if ((payload_len && !payload) || payload_len > NET_FRAME_MAX - 42u) {
        return -1;
    }
    udp_len = (uint16_t)(8u + payload_len);
    total_len = (uint16_t)(20u + udp_len);
    net_memzero(frame, 42u + payload_len);
    net_write_eth_on(ns, ifindex, frame, dst_mac, ETH_TYPE_IPV4);
    ip[0] = 0x45;
    ip[1] = tos;
    net_put_u16(ip + 2, total_len);
    net_put_u16(ip + 4, net_ipv4_id++);
    net_put_u16(ip + 6, dont_fragment ? 0x4000 : 0);
    ip[8] = ttl;
    ip[9] = IPV4_PROTO_UDP;
    net_put_u32(ip + 12, src_ip);
    net_put_u32(ip + 16, dst_ip);
    net_put_u16(ip + 10, net_checksum(ip, 20));
    net_put_u16(udp, src_port);
    net_put_u16(udp + 2, dst_port);
    net_put_u16(udp + 4, udp_len);
    net_put_u16(udp + 6, 0);
    net_memcpy(udp + 8, payload, payload_len);
    return net_interface_is_ready(ns, ifindex) ? net_interface_transmit(ns, ifindex, frame, 42u + payload_len) : -LINUX_ENETDOWN;
}

/** @brief Build a compatibility UDP frame with TOS zero, TTL 64 and fragmentation permitted.
 * @param ifindex Output device. @param dst_mac Destination MAC.
 * @param src_ip Source address. @param dst_ip Peer address.
 * @param src_port Local port. @param dst_port Peer port.
 * @param payload Borrowed bytes. @param payload_len Bytes.
 * @return Driver result or negative errno. Caller holds network execution ownership.
 */
int net_send_udp_to_mac_on(uint32_t ifindex, const uint8_t *dst_mac, uint32_t src_ip,
                           uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                           const uint8_t *payload, uint32_t payload_len)
{
    return udp_send_frame(NULL, ifindex, dst_mac, src_ip, dst_ip, src_port, dst_port,
                            payload, payload_len, 64, false, 0);
}

/**
 * Net handle udp.
 * @param ip Value supplied by the caller.
 * @param total_len Value supplied by the caller.
 * @param ihl Value supplied by the caller.
 * @param src_ip Value supplied by the caller.
 * @param udp_wait Value supplied by the caller.
 */
void net_handle_udp_on(struct net_namespace *ns, uint32_t ifindex, const uint8_t *ip, uint32_t total_len,
                           uint32_t ihl, uint32_t src_ip,
                           struct net_udp_wait *udp_wait)
{
    const uint8_t *udp;
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t udp_len;
    uint32_t payload_len;
    if (total_len < ihl + 8u) {
        return;
    }
    udp = ip + ihl;
    src_port = net_get_u16(udp);
    dst_port = net_get_u16(udp + 2);
    udp_len = net_get_u16(udp + 4);
    if (udp_len < 8u || ihl + udp_len > total_len) {
        return;
    }
    if (net_get_u16(udp + 6)) {
        uint32_t sum = net_checksum_partial(0, ip + 12, 8);
        sum += IPV4_PROTO_UDP + udp_len;
        if (net_checksum_finish(net_checksum_partial(sum, udp, udp_len))) return;
    }
    net_udp_input_ex(ns, src_ip, net_get_u32(ip + 16), src_port, dst_port,
                       udp + 8, udp_len - 8, (int)ifindex, ip[8]);
    if (!udp_wait || udp_wait->done || (udp_wait->ifindex && udp_wait->ifindex != ifindex)) return;
    if (udp_wait->src_port && src_port != udp_wait->src_port) {
        return;
    }
    if (udp_wait->dst_port && dst_port != udp_wait->dst_port) {
        return;
    }
    if (udp_wait->src_ip && src_ip != udp_wait->src_ip) {
        return;
    }
    payload_len = udp_len - 8u;
    if (payload_len > udp_wait->capacity) {
        payload_len = udp_wait->capacity;
    }
    net_memcpy(udp_wait->payload, udp + 8, payload_len);
    udp_wait->length = payload_len;
    udp_wait->done = 1;
}

/** @brief Receive UDP on the primary compatibility interface.
 * @param ip Packet. @param total_len IP size. @param ihl Header bytes.
 * @param src_ip Host-order source. @param wait Optional waiter. */
void net_handle_udp(const uint8_t *ip, uint32_t total_len, uint32_t ihl,
                     uint32_t src_ip, struct net_udp_wait *wait)
{
    net_handle_udp_on(NULL, netdev_next(0), ip, total_len, ihl, src_ip, wait);
}

/** @copydoc net_ipv4_send_udp_options_tos */
int net_ipv4_send_udp_options_tos(struct net_namespace *ns, uint32_t ifindex, uint32_t source,
                                   uint32_t destination, uint16_t source_port, uint16_t destination_port,
                                   const void *data, uint32_t length, uint8_t ttl, bool dont_fragment,
                                   uint8_t tos)
{
    if (length > 1472 || (length && !data)) return -LINUX_EMSGSIZE;
    struct net_ipv4_path path;
    int result = net_ipv4_route_lookup(ns, destination, source, ifindex, &path);
    if (result < 0) return result;
    if (path.ifindex == NET_IF_LOOPBACK) return -LINUX_ENETUNREACH;
    uint8_t mac[6];
    struct net_interface *interface = net_interface_get(ns, path.ifindex);
    if (destination == UINT32_MAX || (interface && destination == interface->broadcast))
        net_memcpy(mac, net_broadcast_mac, 6);
    else if ((destination & 0xf0000000u) == 0xe0000000u) {
        const uint8_t group_mac[6] = {1, 0, 0x5e, (uint8_t)((destination >> 16) & 0x7f),
            (uint8_t)(destination >> 8), (uint8_t)destination};
        net_memcpy(mac, group_mac, sizeof(group_mac));
    }
    else if (net_resolve_mac_on(ns, path.ifindex, path.next_hop, 1000, mac) < 0)
        return -LINUX_EHOSTUNREACH;
    result = udp_send_frame(ns, path.ifindex, mac, path.source, destination,
                              source_port, destination_port, data, length, ttl, dont_fragment, tos);
    return result < 0 ? result : 0;
}

/** @copydoc net_ipv4_send_udp_options */
int net_ipv4_send_udp_options(struct net_namespace *ns, uint32_t ifindex, uint32_t source,
                               uint32_t destination, uint16_t source_port, uint16_t destination_port,
                               const void *data, uint32_t length, uint8_t ttl, bool dont_fragment)
{
    return net_ipv4_send_udp_options_tos(ns, ifindex, source, destination, source_port,
                                          destination_port, data, length, ttl, dont_fragment, 0);
}

/** @copydoc net_ipv4_send_udp_on */
int net_ipv4_send_udp_on(struct net_namespace *ns, uint32_t ifindex, uint32_t source,
                          uint32_t destination, uint16_t source_port, uint16_t destination_port,
                          const void *data, uint32_t length)
{
    return net_ipv4_send_udp_options(ns, ifindex, source, destination, source_port,
                                       destination_port, data, length, 64, false);
}

/** @brief Send initial-network UDP with automatic output device selection.
 * @param source Optional source. @param destination Peer. @param source_port Local port.
 * @param destination_port Peer port. @param data Payload. @param length Bytes.
 * @return Zero or negative errno. */
int net_ipv4_send_udp(uint32_t source, uint32_t destination, uint16_t source_port,
                       uint16_t destination_port, const void *data, uint32_t length)
{
    return net_ipv4_send_udp_on(NULL, 0, source, destination, source_port, destination_port, data, length);
}

/** @brief Build a legacy UDP frame using destination-based route selection.
 * @param mac Destination MAC. @param source IPv4 source. @param destination Peer.
 * @param source_port Local port. @param destination_port Peer port.
 * @param data Payload. @param length Bytes. @return Driver result or negative errno. */
int net_send_udp_to_mac(const uint8_t *mac, uint32_t source, uint32_t destination,
    uint16_t source_port, uint16_t destination_port, const uint8_t *data, uint32_t length)
{
    struct net_ipv4_path path;
    int result = net_ipv4_route_lookup(NULL, destination, source, 0, &path);
    if (result < 0) return result;
    return net_send_udp_to_mac_on(path.ifindex, mac, source, destination,
                                  source_port, destination_port, data, length);
}
