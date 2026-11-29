/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_INTERFACE_H
#define RELIEFNT_NET_INTERFACE_H

#include <reliefnt/types.h>
#include <reliefos/net_abi.h>

struct net_namespace;

/* IPv4 values in this interface are in host byte order. Calls run under the
 * network execution owner; pointers returned by get are borrowed until the
 * interface is removed. Scope arguments are borrowed, with NULL selecting the
 * permanent initial network. Physical interface indices are never reused. */
#define NET_IF_LOOPBACK 1u
#define NET_IF_NAME_LEN 16u

struct net_interface {
    struct net_interface *next;
    uint32_t index;
    struct reliefos_net_config config;
    uint32_t broadcast;
    uint32_t default_metric;
    bool up;
};

struct net_ipv4_route {
    uint32_t destination, mask, gateway, ifindex, metric, flags;
};

/** @brief One namespace-owned, explicitly configured IPv4 route. */
struct net_ipv4_route_node {
    struct net_ipv4_route_node *next;
    struct net_ipv4_route route;
};

struct net_ipv4_path {
    uint32_t source, destination, next_hop, ifindex;
};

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
/** @brief Test for a live interface within one network.
 * @param ns Borrowed network, NULL for the initial network.
 * @param index Interface index. @return True for a visible interface.
 */
bool net_interface_exists(struct net_namespace *ns, uint32_t index);
/** @brief Test administrative and carrier readiness within one network.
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

/** @brief Set/query a bound device with Linux socket permissions and usercopy.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param set Update when true. @param address User name. @param length Size or socklen pointer.
 * @param index Current/output bound index. @return Zero or negative errno. */
int net_interface_device_option(struct net_namespace *ns, bool set, uint64_t address, uint64_t length, uint32_t *index);

#endif
