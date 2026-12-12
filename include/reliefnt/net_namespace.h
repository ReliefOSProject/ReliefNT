/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_NAMESPACE_H
#define RELIEFNT_NET_NAMESPACE_H

#include <stdint.h>
#include <reliefnt/net_interface.h>

struct user_namespace;
struct net_ipv6_state;
struct net_nexthop_node;
struct net_arp_cache;

/** @brief Reference-counted network identity with an immutable user owner.
 * NULL denotes the permanent initial network namespace. Tasks and sockets own
 * independent references. Execution ownership serializes namespace publication.
 */
struct net_namespace {
    uint64_t references;
    uint64_t nsfs_inode;
    struct user_namespace *user_ns;
    struct net_interface *interfaces;
    struct net_interface loopback;
    struct net_ipv4_route_node *ipv4_routes;
    struct net_nexthop_node *nexthops;
    struct net_ipv6_state *ipv6;
    uint32_t ping_group_range[2];
    bool ping_groups_set;
    uint64_t udp_loopback_bytes;
    uint64_t udp_loopback_packets;
    struct net_arp_cache *arp;
    struct net_namespace *retired_next;
    uint32_t tcp_orphans; /* Protocol-owned sockets with no namespace reference. */
};

/** @brief Allocate an empty network identity and retain its user owner.
 * @param owner Borrowed user namespace, NULL for the initial user namespace.
 * @param out Required output, cleared on failure, owning one reference on success.
 * @return Zero, -EINVAL or -ENOMEM. Caller supplies execution ownership and
 * authorization. The namespace starts with its own down, unconfigured loopback
 * and empty IPv4 and IPv6 protocol tables. Hardware interfaces stay in the initial network.
 */
int net_namespace_create(struct user_namespace *owner, struct net_namespace **out);

/** @brief Retain a live network identity without allocating or taking locks.
 * @param ns Borrowed namespace, nullable for the permanent initial namespace.
 * @return The same pointer with one additional owned reference.
 */
struct net_namespace *net_namespace_get(struct net_namespace *ns);

/** @brief Release a network identity, protocol state, interfaces and user owner.
 * @param ns Owned reference, nullable for the permanent initial namespace.
 * Does not acquire scheduler or network locks or access task state.
 */
void net_namespace_put(struct net_namespace *ns);

/** @brief Remove retired namespaces' paired links under execution ownership. */
void net_namespace_reap(void);

/** @brief Release protocol-owned TCP sockets from a retired namespace. */
void net_tcp_namespace_exit(struct net_namespace *ns);

#endif
