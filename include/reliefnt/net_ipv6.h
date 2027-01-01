/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_IPV6_H
#define RELIEFNT_NET_IPV6_H
#include <linux/in6.h>
#include <reliefnt/types.h>
struct text_stream;
struct net_namespace;
struct net_ipv6_state;
struct net_nexthop;
struct sock_extended_err;
struct sockaddr_storage;

/** @brief Allocate empty IPv6 tables and publish their namespace maintenance link.
 * @param ns Borrowed, unpublished owning network under execution ownership.
 * @return Owned state, or NULL on allocation failure. Retains no namespace reference.
 */
struct net_ipv6_state *net_ipv6_state_create(struct net_namespace *ns);

/** @brief Unlink and release all IPv6 state during final namespace destruction.
 * @param state Owned noninitial state, with no servicing poll reference remaining.
 */
void net_ipv6_state_destroy(struct net_ipv6_state *state);
#define NET_IPV6_IF_LOOPBACK 1u
#define NET_IPV6_IF_ETHERNET 2u /* Legacy default when no NIC is registered. */
#define NET_IPV6_ADDR_TENTATIVE 0x40u
#define NET_IPV6_ADDR_DADFAILED 0x08u
#define NET_IPV6_ADDR_DEPRECATED 0x20u
#define NET_IPV6_ADDR_PERMANENT 0x80u
#define NET_IPV6_ADDR_NODAD 0x02u
#define NET_IPV6_ADDR_MANAGETEMPADDR 0x100u
#define NET_IPV6_ADDR_NOPREFIXROUTE 0x200u

#define NET_IPV6_CONF_ALL 0u
#define NET_IPV6_CONF_DEFAULT UINT32_MAX

/** @brief Namespace-local IPv6 host controls using Linux sysctl value semantics. */
enum net_ipv6_control {
    NET_IPV6_DISABLE,
    NET_IPV6_ACCEPT_RA,
    NET_IPV6_HOP_LIMIT,
    NET_IPV6_ADDR_GEN_MODE,
    NET_IPV6_USE_TEMPADDR,
    NET_IPV6_CONTROL_COUNT
};

/** @brief Read an IPv6 host control under network execution ownership.
 * @param ns Borrowed network, NULL for the initial network.
 * @param ifindex Stable live interface index, CONF_ALL or CONF_DEFAULT.
 * @param control Checked control selector. @param value Required copied output.
 * @return Zero or negative errno. Does not allocate or retain references.
 */
int net_ipv6_control_get(struct net_namespace *ns, uint32_t ifindex,
                         enum net_ipv6_control control, int *value);
/** @brief Apply an authorized IPv6 host control and its protocol side effects.
 * @param ns Borrowed network, NULL for the initial network.
 * @param ifindex Stable live interface index, CONF_ALL or CONF_DEFAULT.
 * @param control Checked control selector. @param value Requested signed value.
 * @return Zero or negative errno. Unsupported privacy modes return EOPNOTSUPP.
 * Requires execution ownership. The default affects future interfaces. All
 * propagates disable_ipv6 and addr_gen_mode to defaults and existing links.
 * Allocation or capacity failure preserves visible controls and protocol state.
 * Authorization belongs to the caller and must use the target network owner.
 */
int net_ipv6_control_set(struct net_namespace *ns, uint32_t ifindex,
                         enum net_ipv6_control control, int value);

/** @brief Test whether Linux bind uses an address's interface scope ID.
 * @param address Borrowed network-order IPv6 address.
 * @return True for link-local unicast and interface/link-local multicast.
 * Pure classification; no mutable state or ownership transfer. */
static inline bool net_ipv6_needs_scope_id(const struct in6_addr *address)
{
    const uint8_t *bytes = address->s6_addr;
    return (bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80) ||
           (bytes[0] == 0xff && ((bytes[1] & 0x0f) == 1 || (bytes[1] & 0x0f) == 2));
}

/* Network byte-order addresses; deadlines are uptime milliseconds, UINT64_MAX is infinite.
 * All APIs below require existing kernel execution ownership, never raw IRQ context.
 * Snapshots are copies and do not transfer references or expose internal pointers. */
struct net_ipv6_address {
    struct in6_addr address;
    uint32_t ifindex, prefix_length, flags, scope, route_metric;
    uint64_t preferred_until, valid_until;
};
struct net_ipv6_route {
    struct in6_addr destination, gateway, preferred_source;
    uint32_t prefix_length, ifindex, metric, flags;
    uint32_t nexthop_id;
    uint8_t protocol, preference;
    bool onlink;
    uint64_t valid_until;
};
struct net_ipv6_neighbor {
    struct in6_addr address;
    uint8_t mac[6];
    uint32_t ifindex, state;
};
struct net_ipv6_path {
    struct in6_addr source, destination, next_hop;
    uint32_t ifindex, mtu;
};
/** @brief Reset initial-network IPv6 state and configure its active interfaces.
 * Preserves all other network namespaces and requires network execution ownership.
 */
void net_ipv6_init(void);
/** @brief Retire state of the first live NIC, or the legacy default when none exists. */
void net_ipv6_detached(void);
/** @brief Retire state owned by the specified NIC, including after registry removal.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param ifindex Stable interface index. */
void net_ipv6_detached_on(struct net_namespace *ns, uint32_t ifindex);
/** @brief Apply Ethernet state to the first live NIC or the legacy default.
 * @param up New administrative state. */
void net_ipv6_link_changed(bool up);
/** @brief Apply administrative state to one network's loopback or Ethernet link.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param ifindex Stable interface index. @param up New administrative state.
 * @return Zero, -ENOMEM for link allocation, -ENOBUFS for full loopback tables,
 * or -ENODEV for an invalid interface. Loopback capacity failure preserves both tables.
 * Before initialization, state is applied later by the initialization scan. */
int net_ipv6_link_changed_on(struct net_namespace *ns, uint32_t ifindex,bool up);
/** @brief Advance protocol timers and deferred loopback work in every live network.
 * @return True if at least one queued loopback packet was processed.
 * Pins the servicing network across transport callbacks under execution ownership.
 */
bool net_ipv6_poll(void);
/** @brief Indicate receive/timer work requiring the task-context network pump.
 * @return True when bounded maintenance should remain enabled. */
bool net_ipv6_maintenance_pending(void);
/** @brief Validate a frame on the first live NIC or the legacy default.
 * @param frame Borrowed complete Ethernet frame. @param length Available bytes. */
void net_ipv6_input(const uint8_t *frame,uint32_t length);
/** @brief Validate and dispatch a frame received on the specified NIC.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param ifindex Stable receiving interface index. @param frame Borrowed Ethernet frame.
 * @param length Available bytes. */
void net_ipv6_input_on(struct net_namespace *ns, uint32_t ifindex,const uint8_t *frame,uint32_t length);
/** @brief Select a route and usable source without borrowing mutable state.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param destination Required destination. @param scope Explicit interface or zero.
 * @param bound Optional local source, zero-address means automatic. @param out_path Output.
 * @return Zero or negative Linux errno, including ENETUNREACH/EADDRNOTAVAIL. */
int net_ipv6_route(struct net_namespace *ns, const struct in6_addr *destination,uint32_t scope,
                   const struct in6_addr *bound,struct net_ipv6_path *out_path);
/** @brief Send or retain a checked transport message for resolved IPv6 output.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param path Selected route copy. @param protocol Next-header protocol.
 * @param data Borrowed transport message including header and checksum. @param length Bytes.
 * @param hops Hop limit, -1 selects default. @param flowinfo Network-order flow information.
 * @param dont_fragment Reject oversize payload instead of source fragmentation.
 * @param multicast_loop Also deliver locally to joined multicast groups when true.
 * @return Accepted payload bytes or negative Linux errno. Loopback is deferred to poll. */
int net_ipv6_output(struct net_namespace *ns, const struct net_ipv6_path *path,uint8_t protocol,
                    const void *data,uint32_t length,int hops,uint32_t flowinfo,
                    bool dont_fragment,bool multicast_loop);
/** @brief Compute an IPv6 upper-layer pseudo-header checksum.
 * @param source Source. @param destination Destination. @param protocol Next header.
 * @param data Borrowed upper-layer bytes. @param length Upper-layer byte length.
 * @return Internet checksum, zero when validating an intact checksummed message. */
uint16_t net_ipv6_checksum(const struct in6_addr *source,const struct in6_addr *destination,
                           uint8_t protocol,const void *data,uint32_t length);
/** @brief Copy address entries and return the total live count.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param out Optional output. @param capacity Entry capacity. @return Total count. */
uint32_t net_ipv6_addresses(struct net_namespace *ns, struct net_ipv6_address *out,uint32_t capacity);
/** @brief Copy routes and return their total live count.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param out Optional output. @param capacity Entry capacity. @return Total count. */
uint32_t net_ipv6_routes(struct net_namespace *ns, struct net_ipv6_route *out,uint32_t capacity);
/** @brief Copy neighbor entries and return their total live count.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param out Optional output. @param capacity Entry capacity. @return Total count. */
uint32_t net_ipv6_neighbors(struct net_namespace *ns, struct net_ipv6_neighbor *out,uint32_t capacity);
/** @brief Add/update or remove an address with DAD and lifetime handling.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param address Checked native configuration. @param remove Remove when true.
 * @return Zero or negative Linux errno; authorization belongs to caller. */
int net_ipv6_address_update(struct net_namespace *ns, const struct net_ipv6_address *address,bool remove);
/** @brief Add/update or remove a metric-qualified route in stable insertion order.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param route Checked native route, including its identity's metric.
 * @param remove Remove when true.
 * @return Zero or negative Linux errno; authorization belongs to caller. */
int net_ipv6_route_update(struct net_namespace *ns, const struct net_ipv6_route *route,bool remove);
/** @brief Replace resolved nexthop data or retire dependent IPv6 routes.
 * @param ns Borrowed network. @param id Existing nexthop ID.
 * @param nexthop Copied replacement, or NULL to remove dependent routes.
 * Requires execution ownership. Cannot fail or allocate. The caller publishes
 * notifications after completing both protocol tables.
 */
void net_ipv6_nexthop_changed(struct net_namespace *ns, uint32_t id,
                              const struct net_nexthop *nexthop);
/** @brief Retain/release multicast membership and update MLD host state.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param address Multicast group. @param ifindex Selected interface. @param delta +1/-1.
 * @return Zero or negative Linux errno. */
int net_ipv6_multicast_change(struct net_namespace *ns, const struct in6_addr *address,uint32_t ifindex,int delta);
/** @brief Apply IPv6 address/route socket ioctls using checked user memory.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param request Linux ioctl. @param address User argument. @return Zero/negative errno. */
int net_ipv6_interface_ioctl(struct net_namespace *ns, uint32_t request,uint64_t address);

/* Transport callbacks consume only validated, reassembled packets under execution ownership. */
/** @brief Deliver one checksummed UDP payload to matching sockets.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param source Peer. @param destination Local. @param source_port Peer host-order port.
 * @param destination_port Local host-order port. @param data Borrowed payload.
 * @param length Payload bytes. @param ifindex Interface. @param hops Received hop limit.
 * @return True when delivered; false permits ICMPv6 port-unreachable. */
bool net_udp6_input(struct net_namespace *ns, const struct in6_addr *source,const struct in6_addr *destination,
                     uint16_t source_port,uint16_t destination_port,const void *data,
                     uint32_t length,uint32_t ifindex,uint8_t hops);
/** @brief Deliver a checked TCP segment to the shared TCP engine.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param source Peer. @param destination Local. @param data TCP bytes.
 * @param length TCP length. @param ifindex Receiving interface. */
void net_tcp6_input(struct net_namespace *ns, const struct in6_addr *source,const struct in6_addr *destination,
                     const void *data,uint32_t length,uint32_t ifindex);
/** @brief Deliver an IPv6 upper-layer message to matching raw sockets.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param source Peer. @param destination Local. @param protocol Next header.
 * @param data Borrowed bytes. @param length Length. @param ifindex Interface.
 * @param hops Received hop limit. */
void net_raw6_input(struct net_namespace *ns, const struct in6_addr *source,const struct in6_addr *destination,
                     uint8_t protocol,const void *data,uint32_t length,
                     uint32_t ifindex,uint8_t hops);
/** @brief Associate a validated ICMPv6 error quote with transport state.
 * @param packet Quoted original IPv6 packet. @param length Available quote bytes.
 * @param error Positive Linux errno. @param mtu Reported MTU or zero. */
void net_ipv6_socket_error(const uint8_t *packet,uint32_t length,int error,uint32_t mtu);
/** @brief Deliver an asynchronous error for a specific receiving or transmitting interface.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param ifindex Interface index, zero to skip interface filtering. @param packet Quoted packet.
 * @param length Available quote bytes. @param error Positive Linux errno. @param mtu MTU or zero.
 * This compatibility entry constructs SO_EE_ORIGIN_LOCAL metadata without an
 * offender. Wire ICMPv6 uses net_ipv6_socket_extended_error_on() to retain its
 * origin, type, code and sender. Caller holds network execution ownership. */
void net_ipv6_socket_error_on(struct net_namespace *ns, uint32_t ifindex,const uint8_t *packet,uint32_t length,int error,uint32_t mtu);
/** @brief Deliver a validated ICMPv6 error with its original wire metadata.
 * @param ns Borrowed ingress network, NULL for the initial network.
 * @param ifindex Ingress link, zero disables link filtering.
 * @param packet Borrowed original IPv6 quote. @param length Available quote bytes.
 * @param error Positive errno, ICMP origin/type/code and MTU under execution ownership.
 * @param offender Borrowed native ICMP source, or NULL for a locally generated error.
 * UDP and raw/ping retain owned metadata when IPV6_RECVERR is enabled. Ping
 * quotes must match the echo identifier. TCP receives pending-error notification.
 * Queue allocation failure preserves pending errno. No borrowed storage escapes.
 */
void net_ipv6_socket_extended_error_on(struct net_namespace *ns, uint32_t ifindex,
    const uint8_t *packet, uint32_t length, const struct sock_extended_err *error,
    const struct sockaddr_storage *offender);
/** @brief Render the initial network's tcp6/udp6/raw6 state without driving I/O.
 * @param stream Slice output. @param leaf Requested standard proc basename. */
void net_ipv6_transport_proc_emit(struct text_stream *stream,const char *leaf);
/** @brief Render a network's tcp6/udp6/raw6 state without driving I/O.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param stream Caller-owned output slice. @param leaf Standard proc basename.
 */
void net_ipv6_transport_proc_emit_on(struct net_namespace *ns, struct text_stream *stream, const char *leaf);
/** @brief Notify the selected network's route subscribers of protocol state changes.
 * Runs under execution ownership and retains the previous baseline on OOM.
 * @param ns Borrowed network, NULL for the permanent initial network.
 */
void netlink_ipv6_changed(struct net_namespace *ns);
#endif
