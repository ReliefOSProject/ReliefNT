/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_INTERFACE_H
#define RELIEFNT_NET_INTERFACE_H

#include <reliefnt/types.h>
#include <reliefos/net_abi.h>
#include <reliefnt/e1000.h>
#include <reliefnt/proc_stats.h>

struct net_namespace;
struct net_nexthop;
struct net_wlan_station;

/* IPv4 values in this interface are in host byte order. Calls run under the
 * network execution owner; pointers returned by get are borrowed until the
 * interface is removed. Scope arguments are borrowed, with NULL selecting the
 * permanent initial network. Physical interface indices are never reused. */
#define NET_IF_LOOPBACK 1u
#define NET_IF_NAME_LEN 16u
#define NET_IF_DEVICE_PATH_LEN 128u

/** @brief Primary address policy. Zero deadlines retain legacy permanent state. */
struct net_ipv4_address_state {
    uint32_t flags, scope, metric;
    uint64_t preferred_until, valid_until;
};

struct net_interface {
    struct net_interface *next;
    uint32_t index;
    char name[NET_IF_NAME_LEN];
    uint8_t name_assign_type; /* Linux NET_NAME_UNKNOWN/ENUM/RENAMED values. */
    struct reliefos_net_config config;
    uint32_t broadcast;
    uint32_t default_metric;
    struct net_ipv4_address_state ipv4_address;
    struct e1000_info device; /* Immutable identity retained through registry removal. */
    struct net_wlan_station *wlan; /* Owned station, or NULL for other links. */
    bool up;
    struct net_interface *peer; /* Set for both endpoints of a live veth pair. */
    struct net_namespace *net_ns; /* Borrowed scope of a virtual endpoint. */
    uint32_t mtu, pending_packets;
    uint8_t mac[6];
    struct net_proc_counters counters;
};

/** @brief Check whether the interface has a published PCI sysfs parent. */
static inline bool net_interface_has_pci_parent(const struct net_interface *iface)
{
    return iface->device.present && iface->device.bus_type == RELIEFNT_NETDEV_BUS_PCI;
}

struct net_veth_config {
    struct net_namespace *net_ns;
    const char *name;
    uint32_t index, mtu;
    const uint8_t *mac;
    bool up;
};

struct net_veth_frame {
    struct net_veth_frame *next;
    struct net_interface *receiver;
    uint32_t length;
    uint8_t data[];
};

/** @brief Publish both down endpoints, or leave both network tables unchanged. */
int net_veth_create(const struct net_veth_config *first, const struct net_veth_config *second);
/** @brief Remove the pair and all its queued packets and protocol state. */
int net_veth_delete(struct net_interface *iface);
/** @brief Move a virtual endpoint, clearing its old addresses and routes. */
int net_veth_move(struct net_interface *iface, struct net_namespace *target, const char *name);
/** @brief Dequeue an owned frame. The receiver stays borrowed through this turn. */
struct net_veth_frame *net_veth_receive(void);
bool net_veth_pending(void);

/** @brief Query Ethernet link properties under network execution ownership. */
const uint8_t *net_interface_mac(struct net_namespace *ns, uint32_t index);
bool net_interface_carrier(struct net_namespace *ns, uint32_t index);
uint32_t net_interface_mtu(const struct net_interface *iface);
int net_interface_set_mtu(struct net_interface *iface, uint32_t mtu);
int net_interface_set_mac(struct net_interface *iface, const uint8_t mac[6]);
void net_interface_counters(struct net_namespace *ns, uint32_t index, struct net_proc_counters *out);
/**
 * @brief Submit an Ethernet frame under network execution ownership.
 *
 * WLAN interfaces require an active association. Before controlled-port
 * authorization, only frames accepted by the station's EAPOL policy pass.
 * Physical devices consume the frame synchronously, while veth queues a copy.
 *
 * @param ns Borrowed network namespace, or NULL for the initial namespace.
 * @param index Interface index in the selected namespace.
 * @param frame Borrowed Ethernet frame, valid for the duration of this call.
 * @param length Frame length in bytes, including the Ethernet header.
 * @return Zero on acceptance or an accounted veth drop, or a negative Linux
 * error for unavailable links, denied frames, invalid lengths or queue errors.
 */
int net_interface_transmit(struct net_namespace *ns, uint32_t index, const void *frame, uint32_t length);

struct net_ipv4_route {
    uint32_t destination, mask, gateway, ifindex, metric, flags;
    uint32_t preferred_source, nexthop_id;
    uint8_t protocol, scope;
    bool onlink;
};

/** @brief One namespace-owned, explicitly configured IPv4 route. */
struct net_ipv4_route_node {
    struct net_ipv4_route_node *next;
    struct net_ipv4_route route;
};

struct net_ipv4_path {
    uint32_t source, destination, next_hop, ifindex;
};

/** @brief Copied resolved IPv4 neighbor with its Ethernet interface identity. */
struct net_ipv4_neighbor {
    uint32_t address, ifindex;
    uint8_t mac[6];
};

/** @brief Copy live ARP mappings visible in one network under execution ownership.
 * @param ns Borrowed scope, NULL for the initial hardware-owning network.
 * @param out Optional output array of copied entries.
 * @param capacity Entry capacity. @return Total live count, including uncopied entries.
 */
void net_arp_forget_interface(struct net_namespace *ns, uint32_t index);
uint32_t net_ipv4_neighbors(struct net_namespace *ns, struct net_ipv4_neighbor *out,
                            uint32_t capacity);

/** @brief Register one hardware interface; zero or a negative Linux errno. */
int net_interface_register(uint32_t index);
/** @brief Remove a hardware interface and its routes; no borrowed pointer survives. */
void net_interface_remove(uint32_t index);
/** @brief Borrow an interface, including the namespace's own loopback.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param index Interface index.
 * @return State until hardware removal or final namespace release, or NULL.
 */
struct net_interface *net_interface_get(struct net_namespace *ns, uint32_t index);
/** @brief Enumerate one network's live interface indices, including loopback.
 * @param ns Borrowed network, NULL for the initial network.
 * @param after Exclusive lower index bound, zero to start.
 * @return Next index, or zero at the end. No state is allocated or retained.
 */
uint32_t net_interface_next(struct net_namespace *ns, uint32_t after);
/** @brief Resolve an exact interface name within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param name NUL-terminated name, nullable.
 * @return Live index, or zero when absent or invalid.
 */
uint32_t net_interface_index(struct net_namespace *ns, const char *name);
/** @brief Write a live interface's name within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index. @param out Required name buffer.
 * @return True with a NUL-terminated name, false when absent or invalid.
 */
bool net_interface_name(struct net_namespace *ns, uint32_t index, char out[NET_IF_NAME_LEN]);
/** @brief Rename an authorized interface within its owning network.
 * @param ns Borrowed scope, NULL for the initial network.
 * @param index Stable interface index. @param name Required bounded Linux name.
 * @return Zero or negative errno. Invalid names and collisions preserve state.
 * A single %d selects the first available unit below 32768. Same-name requests
 * are no-ops. Renames preserve administrative state, publish a scoped move with
 * DEVPATH_OLD, and notify route subscribers. Execution ownership is required.
 */
int net_interface_rename(struct net_namespace *ns, uint32_t index, const char *name);
/** @brief Format a live interface's canonical kernel device path.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Never-reused hardware index or namespace-local loopback.
 * @param out Required fixed-size buffer, cleared on failure.
 * @return Zero or -ENODEV. Execution ownership preserves the registration-time
 * PCI identity after the hardware registry unlinks and before interface removal.
 */
int net_interface_device_path(struct net_namespace *ns,uint32_t index,
                               char out[NET_IF_DEVICE_PATH_LEN]);
/** @brief Publish one network-scoped event for a live interface identity.
 * @param ns Borrowed network. @param index Interface still in its network table.
 * @param action Kernel-owned validated kobject action.
 * @param uuid Optional synthetic UUID, copied before return.
 * Execution ownership required. Removal uses the cached registration identity,
 * even after the hardware registry has unlinked the device. Queue failure is
 * reported to subscribers through the netlink overrun state.
 */
void net_interface_uevent(struct net_namespace *ns,uint32_t index,
                          const char *action,const char *uuid);
/** @brief Test for a live interface within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index. @return True for a visible interface.
 */
bool net_interface_exists(struct net_namespace *ns, uint32_t index);
/** @brief Test administrative, carrier and wireless controlled-port readiness.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index. @return True when up and ready for traffic.
 */
bool net_interface_is_ready(struct net_namespace *ns, uint32_t index);
/** @brief Test the administrative state within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index. @return True for a visible, up interface.
 */
bool net_interface_is_up(struct net_namespace *ns, uint32_t index);
/** @brief Set administrative state after the caller authorizes the operation.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index. @param up Requested administrative state.
 * @return Zero or a negative interface/protocol allocation or capacity error.
 * First enabling an unconfigured loopback assigns 127.0.0.1/8 and ::1/128.
 * IPv6 setup failure preserves administrative state and loopback tables.
 * The caller publishes notifications after dependent state changes.
 */
int net_interface_set_up(struct net_namespace *ns, uint32_t index, bool up);
/** @brief Resolve a local IPv4 address within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param ip Host-order IPv4 address.
 * @return Assigned interface, or zero. Configured 127/8 loopback accepts the
 * entire 127/8 range. Administrative state is checked by the routing caller.
 */
uint32_t net_interface_for_ipv4(struct net_namespace *ns, uint32_t ip);
/** @brief Copy an interface's IPv4 configuration within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index. @param out Required configuration output.
 * @return Zero, -EINVAL or -ENODEV. Hardware flags are refreshed in the copy.
 */
int net_interface_get_config(struct net_namespace *ns, uint32_t index, struct reliefos_net_config *out);
/** @brief Replace one interface's primary IPv4 address, mask, and broadcast.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index, including loopback. @param address Host-order IP.
 * @param mask Contiguous host-order mask. @param broadcast Host-order broadcast.
 * @return Zero or negative errno. Invalid input preserves configuration.
 * Clears DHCP state, clears the gateway on address removal, and publishes
 * changes to this network's subscribers. Caller supplies authorization.
 */
int net_interface_configure_ipv4(struct net_namespace *ns, uint32_t index, uint32_t address,
                                 uint32_t mask, uint32_t broadcast);
/** @brief Atomically apply a validated primary address and its lifetime policy.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index. @param address Host-order address, zero to clear.
 * @param mask Contiguous host-order mask. @param broadcast Host-order broadcast.
 * @param policy Required copied flags, scope, metric and uptime deadlines.
 * @return Zero or negative errno. Invalid input preserves all state. Clears legacy
 * DHCP ownership and publishes the completed configuration under execution ownership.
 */
int net_interface_set_ipv4(struct net_namespace *ns, uint32_t index, uint32_t address,
                           uint32_t mask, uint32_t broadcast,
                           const struct net_ipv4_address_state *policy);
/** @brief Deprecate or expire primary IPv4 addresses in one borrowed network.
 * @param ns Borrowed network, NULL for the initial network.
 * Requires execution ownership. Expiration clears the address and default gateway
 * and publishes scoped notifications without allocating protocol state.
 */
void net_interface_ipv4_poll(struct net_namespace *ns);
/** @brief Access the first live NIC's compatibility state, or stable fallback. */
struct reliefos_net_config *net_interface_legacy_config(void);
/** @brief Access the first live NIC's administrative flag, or stable fallback. */
bool *net_interface_legacy_up(void);

/** @brief Select a live IPv4 route and source within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param destination Host-order destination. @param source Assigned source or zero.
 * @param scope Required interface index, or zero for automatic selection.
 * @param out Required selected path output, written only on success.
 * @return Zero or a negative Linux routing errno. No state is retained.
 */
int net_ipv4_route_lookup(struct net_namespace *ns, uint32_t destination, uint32_t source, uint32_t scope,
                          struct net_ipv4_path *out);
/** @brief Add, replace or remove an authorized IPv4 route within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param route Required copied input with host-order addresses.
 * @param remove Delete a matching route. @param replace Allow replacement.
 * @return Zero or negative errno. Invalid input and allocation failure preserve
 * existing routes. The network owns explicit entries until deletion or release.
 * The caller publishes notifications after success.
 */
int net_ipv4_route_update(struct net_namespace *ns, const struct net_ipv4_route *route, bool remove, bool replace);
/** @brief Copy connected, default and explicit routes within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param out Optional snapshot array. @param capacity Maximum copied entries.
 * @return Total route count, including entries beyond capacity. Allocation-free.
 */
uint32_t net_ipv4_routes(struct net_namespace *ns, struct net_ipv4_route *out, uint32_t capacity);

/** @brief Remove every explicit IPv4 route for a detached interface.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Removed interface index. Execution ownership is required.
 * Frees owned entries before the corresponding interface state is released.
 */
void net_ipv4_routes_remove_interface(struct net_namespace *ns, uint32_t index);
/** @brief Replace resolved nexthop data or delete dependent IPv4 routes.
 * @param ns Borrowed network. @param id Existing nexthop ID.
 * @param nexthop Copied replacement, or NULL to remove all dependent routes.
 * Requires execution ownership. The caller publishes notifications after updating
 * both protocol tables. The operation cannot fail or allocate.
 */
void net_ipv4_nexthop_changed(struct net_namespace *ns, uint32_t id,
                              const struct net_nexthop *nexthop);

/** @brief Set/query a bound device with Linux socket permissions and usercopy.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param set Update when true. @param option SO_BINDTODEVICE or SO_BINDTOIFINDEX.
 * @param address User name or native int. @param length Size or socklen pointer.
 * @param index Current/output bound index. @return Zero or negative errno. */
int net_interface_device_option(struct net_namespace *ns, bool set, uint32_t option,
                                uint64_t address, uint64_t length, uint32_t *index);

#endif
