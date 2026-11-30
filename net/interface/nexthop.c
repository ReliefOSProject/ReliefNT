/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/heap.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_nexthop.h>
#include <reliefnt/netlink.h>
#include <linux/errno.h>
#include <linux/rtnetlink.h>
#include <linux/socket.h>

/* Serialized by ordinary network execution ownership, as are route tables. */
static struct net_nexthop_node *initial_nexthops;

/** @copydoc net_nexthop_get */
const struct net_nexthop *net_nexthop_get(struct net_namespace *ns, uint32_t id)
{
    for (struct net_nexthop_node *entry = ns ? ns->nexthops : initial_nexthops;
         entry; entry = entry->next) {
        if (entry->value.id == id) return &entry->value;
        if (entry->value.id > id) break;
    }
    return NULL;
}

/** @copydoc net_nexthop_next */
const struct net_nexthop *net_nexthop_next(struct net_namespace *ns, uint32_t after)
{
    for (struct net_nexthop_node *entry = ns ? ns->nexthops : initial_nexthops;
         entry; entry = entry->next)
        if (entry->value.id > after) return &entry->value;
    return NULL;
}

/** @copydoc net_nexthop_update */
int net_nexthop_update(struct net_namespace *ns, const struct net_nexthop *value,
                       bool remove, bool replace, bool create)
{
    if (!value || !value->id) return -LINUX_EINVAL;
    struct net_nexthop_node **slot = ns ? &ns->nexthops : &initial_nexthops;
    while (*slot && (*slot)->value.id < value->id) slot = &(*slot)->next;
    struct net_nexthop_node *entry = *slot;
    bool found = entry && entry->value.id == value->id;
    if (remove) {
        if (!found) return -LINUX_ENOENT;
        struct net_nexthop old = entry->value;
        *slot = entry->next;
        net_ipv4_nexthop_changed(ns, old.id, NULL);
        net_ipv6_nexthop_changed(ns, old.id, NULL);
        kernel_free(entry);
        netlink_network_changed(ns);
        netlink_nexthop_changed(ns, &old, true);
        return 0;
    }
    if (value->family != AF_INET && value->family != AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (value->flags & ~RTNH_F_ONLINK) return -LINUX_EOPNOTSUPP;
    if (!net_interface_exists(ns, value->ifindex)) return -LINUX_ENODEV;
    if ((value->family == AF_INET && value->gateway.ipv4 >= 0xe0000000u) ||
        (value->family == AF_INET6 && value->gateway.ipv6.s6_addr[0] == 0xff))
        return -LINUX_EINVAL;
    if (found) {
        if (!replace) return -LINUX_EEXIST;
        if (entry->value.family != value->family) return -LINUX_EAFNOSUPPORT;
        entry->value = *value;
        net_ipv4_nexthop_changed(ns, value->id, value);
        net_ipv6_nexthop_changed(ns, value->id, value);
    } else {
        if (!create) return -LINUX_ENOENT;
        entry = kernel_malloc(sizeof(*entry));
        if (!entry) return -LINUX_ENOMEM;
        entry->value = *value;
        entry->next = *slot;
        *slot = entry;
    }
    netlink_network_changed(ns);
    netlink_nexthop_changed(ns, value, false);
    return 0;
}

/** @copydoc net_nexthops_remove_interface */
void net_nexthops_remove_interface(struct net_namespace *ns, uint32_t ifindex)
{
    const struct net_nexthop *value;
    uint32_t after = 0;
    while ((value = net_nexthop_next(ns, after))) {
        after = value->id;
        if (value->ifindex == ifindex) {
            struct net_nexthop removed = *value;
            (void)net_nexthop_update(ns, &removed, true, false, false);
        }
    }
}
