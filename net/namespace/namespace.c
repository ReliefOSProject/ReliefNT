/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_nexthop.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>

static struct net_namespace *retired_namespaces;

/** @copydoc net_namespace_create */
int net_namespace_create(struct user_namespace *owner, struct net_namespace **out)
{
    if (!out) return -LINUX_EINVAL;
    *out = NULL;
    struct net_namespace *ns = kernel_malloc(sizeof(*ns));
    if (!ns) return -LINUX_ENOMEM;
    *ns = (struct net_namespace){.references = 1, .user_ns = user_namespace_get(owner),
                                 .loopback = {.index = NET_IF_LOOPBACK}};
    ns->ipv6 = net_ipv6_state_create(ns);
    if (!ns->ipv6) {
        user_namespace_put(ns->user_ns);
        kernel_free(ns);
        return -LINUX_ENOMEM;
    }
    *out = ns;
    return 0;
}

/** @copydoc net_namespace_get */
struct net_namespace *net_namespace_get(struct net_namespace *ns)
{
    if (ns) __atomic_add_fetch(&ns->references, 1, __ATOMIC_RELAXED);
    return ns;
}

static void net_namespace_free(struct net_namespace *ns)
{
    while (ns->ipv4_routes) {
        struct net_ipv4_route_node *route = ns->ipv4_routes;
        ns->ipv4_routes = route->next;
        kernel_free(route);
    }
    while (ns->nexthops) {
        struct net_nexthop_node *entry = ns->nexthops;
        ns->nexthops = entry->next;
        kernel_free(entry);
    }
    user_namespace_put(ns->user_ns);
    kernel_free(ns->arp);
    kernel_free(ns);
}

/** @copydoc net_namespace_put */
void net_namespace_put(struct net_namespace *ns)
{
    if (!ns || __atomic_sub_fetch(&ns->references, 1, __ATOMIC_ACQ_REL)) return;
    net_ipv6_state_destroy(ns->ipv6);
    if (!ns->interfaces && !ns->tcp_orphans) {
        net_namespace_free(ns);
        return;
    }

    /* Final put can run under the scheduler lock. Peer notifications can wake
     * tasks, so run link teardown later with only network execution ownership. */
    struct net_namespace *head = __atomic_load_n(&retired_namespaces, __ATOMIC_RELAXED);
    do {
        ns->retired_next = head;
    } while (!__atomic_compare_exchange_n(&retired_namespaces, &head, ns, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

void net_namespace_reap(void)
{
    struct net_namespace *ns = __atomic_exchange_n(&retired_namespaces, NULL, __ATOMIC_ACQUIRE);
    while (ns) {
        struct net_namespace *next = ns->retired_next;
        if (ns->tcp_orphans) net_tcp_namespace_exit(ns);
        while (ns->interfaces) (void)net_veth_delete(ns->interfaces);
        net_namespace_free(ns);
        ns = next;
    }
}
