/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_NEXTHOP_H
#define RELIEFNT_NET_NEXTHOP_H

#include <reliefnt/types.h>
#include <linux/in6.h>

struct net_namespace;

/** @brief Copied namespace-local single-path nexthop. IPv4 gateways are host order. */
struct net_nexthop {
    uint32_t id, ifindex, flags;
    uint8_t family, scope, protocol;
    union {
        uint32_t ipv4;
        struct in6_addr ipv6;
    } gateway;
};

/** @brief One entry owned by its network until deletion or final namespace release. */
struct net_nexthop_node {
    struct net_nexthop_node *next;
    struct net_nexthop value;
};

/** @brief Borrow an explicitly numbered nexthop under execution ownership.
 * @param ns Borrowed network, NULL for the initial network. @param id Nonzero ID.
 * @return Entry until the next mutation, or NULL. No reference is transferred.
 */
const struct net_nexthop *net_nexthop_get(struct net_namespace *ns, uint32_t id);
/** @brief Enumerate a network's nexthops without allocating a snapshot.
 * @param ns Borrowed network. @param after Exclusive lower ID, zero to begin.
 * @return Next borrowed entry, or NULL at the end. Requires execution ownership.
 */
const struct net_nexthop *net_nexthop_next(struct net_namespace *ns, uint32_t after);
/** @brief Apply an authorized single-path nexthop request atomically.
 * @param ns Borrowed network. @param value Required validated copied input.
 * @param remove Delete the numbered entry and its dependent routes.
 * @param replace Permit replacement. @param create Permit creation when absent.
 * @return Zero or negative errno. Failure preserves the table and all routes.
 * Replacements preserve the family and update every dependent route in place.
 * Successful mutations publish scoped nexthop and route notifications.
 */
int net_nexthop_update(struct net_namespace *ns, const struct net_nexthop *value,
                       bool remove, bool replace, bool create);
/** @brief Remove nexthops and their dependent routes before interface destruction.
 * @param ns Borrowed network. @param ifindex Removed interface index.
 * Requires execution ownership. No entry retains an interface pointer.
 */
void net_nexthops_remove_interface(struct net_namespace *ns, uint32_t ifindex);

#endif
