/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_IPV6_INTERNAL_H
#define RELIEFNT_NET_IPV6_INTERNAL_H

#include <reliefnt/net_ipv6.h>
#include <net/net_namespace.h>
#include <net/addrconf.h>

#define IPV6_ADDR_MAX 16u
#define IPV6_ROUTE_MAX 24u
#define IPV6_NEIGH_MAX 16u
#define IPV6_GROUP_MAX 32u
#define IPV6_PENDING_MAX 8u
#define IPV6_REASM_MAX 4u
#define IPV6_PMTU_MAX 8u

#define IPV6_CONTROL_DEFAULTS { .accept_ra = 1, .hop_limit = 64, .autoconf = 1, \
                                .accept_ra_defrtr = 1, .accept_ra_pinfo = 1, .accept_dad = 1, \
                                .dad_transmits = 1, .rtr_solicits = 3, .mtu6 = 1280 }

struct ipv6_address_slot {
    struct net_ipv6_address value;
    uint64_t dad_at;
    bool used, autonomous, dad_sent, dad_wait_mld;
};
struct ipv6_route_slot {
    struct net_ipv6_route value;
    uint64_t address_until, ra_until;
    bool used, automatic;
};
struct ipv6_neighbor_slot {
    struct net_ipv6_neighbor value;
    uint64_t deadline;
    uint8_t probes;
    bool used;
};
struct ipv6_group_slot {
    struct in6_addr address;
    uint32_t ifindex, refs;
    uint64_t report_at, query_at;
    uint8_t reports;
    bool used, query_pending;
};
struct ipv6_pending {
    struct net_ipv6_path path;
    uint8_t *data;
    uint32_t length, flowinfo;
    int hops;
    uint8_t protocol;
    bool used, loopback, dont_fragment;
};
struct ipv6_reassembly {
    struct in6_addr source, destination;
    uint8_t *data, *bitmap, *prefix;
    uint32_t identification, ifindex, covered, total, highwater, prefix_len, prev_next;
    uint64_t deadline;
    uint8_t next;
    bool used, poisoned, have_first, have_last;
};
struct ipv6_pmtu {
    struct in6_addr destination;
    uint64_t deadline;
    uint32_t ifindex, mtu;
    bool used;
};

/* Indexes are stable identifiers, not dense array positions. */
struct ipv6_link {
    struct ipv6_link *next;
    uint32_t ifindex, mtu, rng_state, base_reachable_ms, retrans_ms;
    uint64_t reachable_ms, reachable_refresh, rs_at, mld_v1_until;
    uint8_t rs_sent;
    bool up;
    struct ipv6_devconf cnf;
};
/** @brief Protocol tables and deferred work owned by one network namespace.
 * Execution ownership serializes the borrowed namespace and maintenance links.
 * A servicing poll owns a namespace reference across transport callbacks.
 */
struct net_ipv6_state {
    struct net_ipv6_state *next;
    struct net *net_ns;
    struct ipv6_address_slot addresses[IPV6_ADDR_MAX];
    struct ipv6_route_slot routes[IPV6_ROUTE_MAX];
    struct ipv6_neighbor_slot neighbors[IPV6_NEIGH_MAX];
    struct ipv6_group_slot groups[IPV6_GROUP_MAX];
    struct ipv6_pending pending[IPV6_PENDING_MAX];
    struct ipv6_reassembly reassembly[IPV6_REASM_MAX];
    struct ipv6_pmtu pmtu[IPV6_PMTU_MAX];
    struct ipv6_link *links;
    struct ipv6_devconf all, defaults;
    uint64_t error_at;
    uint32_t frag_id;
    uint8_t error_count;
    bool initialized;
};

/** @brief Borrow a network's protocol state under execution ownership.
 * @param ns Live network, NULL for the permanent initial network.
 * @return Borrowed state, valid while the namespace remains retained.
 */
struct net_ipv6_state *net_ipv6_state_get(struct net *ns);

/** @brief Release protocol-owned allocations while preserving identity and list links.
 * @param state Borrowed state under execution ownership, with no callback in flight.
 */
void net_ipv6_state_reset(struct net_ipv6_state *state);

#endif
