/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/heap.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <linux/errno.h>
#include <linux/ipv6_route.h>

static struct net_ipv4_route_node *ipv4_routes;

/** @copydoc net_ipv4_routes_remove_interface */
void net_ipv4_routes_remove_interface(struct net_namespace *ns, uint32_t index)
{
    struct net_ipv4_route_node **slot = ns ? &ns->ipv4_routes : &ipv4_routes;
    while (*slot) {
        struct net_ipv4_route_node *entry = *slot;
        if (entry->route.ifindex != index) { slot = &entry->next; continue; }
        *slot = entry->next;
        kernel_free(entry);
    }
}

/** @brief Append a route to an optional bounded snapshot. */
static void ipv4_snapshot_add(struct net_ipv4_route *out, uint32_t capacity,
                              uint32_t *count, struct net_ipv4_route route)
{
    if (out && *count < capacity) out[*count] = route;
    ++*count;
}

/** @copydoc net_ipv4_routes */
uint32_t net_ipv4_routes(struct net_namespace *ns, struct net_ipv4_route *out, uint32_t capacity)
{
    uint32_t count = 0;
    for (uint32_t index = net_interface_next(ns, 0); index;
         index = net_interface_next(ns, index)) {
        struct net_interface *iface = net_interface_get(ns, index);
        if (!iface || !iface->config.local_ip ||
            (index == NET_IF_LOOPBACK && !iface->up)) continue;
        ipv4_snapshot_add(out, capacity, &count, (struct net_ipv4_route){
            .destination = iface->config.local_ip & iface->config.subnet_mask,
            .mask = iface->config.subnet_mask, .ifindex = index, .flags = RTF_UP});
        if (iface->config.gateway_ip)
            ipv4_snapshot_add(out, capacity, &count, (struct net_ipv4_route){
                .gateway = iface->config.gateway_ip, .ifindex = index,
                .metric = iface->default_metric, .flags = RTF_UP | RTF_GATEWAY});
    }
    for (struct net_ipv4_route_node *entry = ns ? ns->ipv4_routes : ipv4_routes; entry; entry = entry->next)
        ipv4_snapshot_add(out, capacity, &count, entry->route);
    return count;
}

/** @brief Replace the current candidate when a usable route has better priority.
 * @param ns Borrowed network, NULL for the initial network.
 * @param candidate Borrowed route being considered.
 * @param destination Host-order destination address.
 * @param scope Required interface, or zero for automatic selection.
 * @param best In/out selected route.
 * @param found In/out flag indicating whether a route has been selected.
 */
static void ipv4_consider(struct net_namespace *ns, const struct net_ipv4_route *candidate, uint32_t destination,
                          uint32_t scope, struct net_ipv4_route *best, bool *found)
{
    if ((scope && candidate->ifindex != scope) ||
        (destination & candidate->mask) != candidate->destination ||
        !net_interface_is_ready(ns, candidate->ifindex)) return;
    if (!*found || candidate->mask > best->mask ||
        (candidate->mask == best->mask && candidate->metric < best->metric) ||
        (candidate->mask == best->mask && candidate->metric == best->metric &&
         candidate->ifindex < best->ifindex)) {
        *best = *candidate;
        *found = true;
    }
}

/** @copydoc net_ipv4_route_lookup */
int net_ipv4_route_lookup(struct net_namespace *ns, uint32_t destination, uint32_t source, uint32_t scope,
                          struct net_ipv4_path *out)
{
    if (!out) return -LINUX_EINVAL;
    if (scope && !net_interface_exists(ns, scope)) return -LINUX_ENODEV;
    if (source && !net_interface_for_ipv4(ns, source)) return -LINUX_EADDRNOTAVAIL;

    uint32_t local = net_interface_for_ipv4(ns, destination);
    if (local) {
        if (scope && scope != local) return -LINUX_ENETUNREACH;
        if (!net_interface_is_up(ns, local)) return -LINUX_ENETDOWN;
        *out = (struct net_ipv4_path){.source = source ? source :
            (local == NET_IF_LOOPBACK ? net_interface_get(ns, local)->config.local_ip : destination),
            .destination = destination, .next_hop = destination, .ifindex = local};
        return 0;
    }
    if (destination == UINT32_MAX) {
        uint32_t index = scope;
        if (!index) {
            for (index = net_interface_next(ns, NET_IF_LOOPBACK); index;
                 index = net_interface_next(ns, index))
                if (net_interface_is_ready(ns, index)) break;
        }
        if (!index || index == NET_IF_LOOPBACK) return -LINUX_ENETUNREACH;
        if (!net_interface_is_ready(ns, index)) return -LINUX_ENETDOWN;
        struct net_interface *iface = net_interface_get(ns, index);
        *out = (struct net_ipv4_path){.source = source ? source : iface->config.local_ip,
            .destination = destination, .next_hop = destination, .ifindex = index};
        return 0;
    }

    struct net_ipv4_route best = {0};
    bool found = false;
    for (uint32_t index = net_interface_next(ns, 0); index;
         index = net_interface_next(ns, index)) {
        struct net_interface *iface = net_interface_get(ns, index);
        if (!iface || !iface->config.local_ip ||
            (index == NET_IF_LOOPBACK && !iface->up)) continue;
        struct net_ipv4_route connected = {
            .destination = iface->config.local_ip & iface->config.subnet_mask,
            .mask = iface->config.subnet_mask, .ifindex = index, .flags = RTF_UP};
        ipv4_consider(ns, &connected, destination, scope, &best, &found);
        if (iface->config.gateway_ip) {
            struct net_ipv4_route def = {.gateway = iface->config.gateway_ip,
                .ifindex = index, .metric = iface->default_metric, .flags = RTF_UP | RTF_GATEWAY};
            ipv4_consider(ns, &def, destination, scope, &best, &found);
        }
    }
    for (struct net_ipv4_route_node *entry = ns ? ns->ipv4_routes : ipv4_routes; entry; entry = entry->next)
        ipv4_consider(ns, &entry->route, destination, scope, &best, &found);
    if (!found) return -LINUX_ENETUNREACH;
    struct net_interface *iface = net_interface_get(ns, best.ifindex);
    if (!source && (!iface || !iface->config.local_ip)) return -LINUX_EADDRNOTAVAIL;
    *out = (struct net_ipv4_path){.source = source ? source : iface->config.local_ip,
        .destination = destination, .next_hop = best.gateway ? best.gateway : destination,
        .ifindex = best.ifindex};
    return 0;
}

/** @copydoc net_ipv4_route_update */
int net_ipv4_route_update(struct net_namespace *ns, const struct net_ipv4_route *input, bool remove, bool replace)
{
    if (!input || ((~input->mask) & ((~input->mask) + 1u)) ||
        (input->flags & ~(RTF_UP | RTF_GATEWAY | RTF_HOST))) return -LINUX_EINVAL;
    struct net_ipv4_route route = *input;
    route.destination &= route.mask;
    if (!!route.gateway != !!(route.flags & RTF_GATEWAY)) return -LINUX_EINVAL;
    if ((route.flags & RTF_HOST) && route.mask != UINT32_MAX) return -LINUX_EINVAL;
    struct net_interface *iface = net_interface_get(ns, route.ifindex);
    if (!iface) return -LINUX_ENODEV;
    if (!remove && route.gateway && (!iface->config.local_ip ||
        (route.gateway & iface->config.subnet_mask) !=
        (iface->config.local_ip & iface->config.subnet_mask))) return -LINUX_ENETUNREACH;
    route.flags |= RTF_UP;

    /* The compatibility configuration owns one default gateway per NIC.
     * This also keeps DHCP's existing default-route updates observable. */
    if (!route.mask && route.gateway) {
        if (remove) {
            if (!iface->config.gateway_ip || iface->config.gateway_ip != route.gateway)
                return -LINUX_ESRCH;
            iface->config.gateway_ip = 0;
            iface->default_metric = 0;
            return 0;
        }
        if (iface->config.gateway_ip && !replace) return -LINUX_EEXIST;
        iface->config.gateway_ip = route.gateway;
        iface->default_metric = route.metric;
        return 0;
    }

    struct net_ipv4_route_node **slot = ns ? &ns->ipv4_routes : &ipv4_routes;
    while (*slot) {
        struct net_ipv4_route *r = &(*slot)->route;
        if (r->destination == route.destination && r->mask == route.mask &&
            r->ifindex == route.ifindex && r->gateway == route.gateway) break;
        slot = &(*slot)->next;
    }
    if (remove) {
        if (!*slot) return -LINUX_ESRCH;
        struct net_ipv4_route_node *entry = *slot;
        *slot = entry->next;
        kernel_free(entry);
        return 0;
    }
    if (*slot) {
        if (!replace) return -LINUX_EEXIST;
        (*slot)->route = route;
        return 0;
    }
    struct net_ipv4_route_node *entry = kernel_malloc(sizeof(*entry));
    if (!entry) return -LINUX_ENOMEM;
    entry->route = route;
    entry->next = NULL;
    *slot = entry;
    return 0;
}
