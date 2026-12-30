/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __NET_NET_NAMESPACE_H
#define __NET_NET_NAMESPACE_H

#include <linux/list.h>
#include <linux/ns_common.h>
#include <linux/rwsem.h>
#include <linux/rculist.h>
#include <linux/sysctl.h>
#include <net/netns/ipv4.h>
#include <net/netns/ipv6.h>
#include <linux/rcupdate.h>
#include <reliefnt/net_interface.h>

typedef struct {
    struct net __rcu *net;
} possible_net_t;

static inline void write_pnet(possible_net_t *pnet, struct net *net)
{
    rcu_assign_pointer(pnet->net, net);
}
static inline struct net *read_pnet(const possible_net_t *pnet)
{
    return rcu_dereference(pnet->net);
}

struct user_namespace;
extern struct net init_net;
struct net_ipv6_state;
struct net_nexthop_node;
struct net_arp_cache;

/** @brief Reference-counted network identity with an immutable user owner.
 * NULL denotes the permanent initial network namespace. Tasks and sockets own
 * independent references. Execution ownership serializes namespace publication.
 */
struct net {
    u32 ifindex, dev_base_seq;
    struct list_head dev_base_head;
    struct ns_common ns;
    struct list_head list, exit_list;
    struct net_generic __rcu *gen;
#ifdef CONFIG_PROC_SYSCTL
    struct ctl_table_set sysctls;
#endif
    struct user_namespace *user_ns;
    struct net_interface *interfaces;
    struct net_interface loopback;
    struct net_ipv4_route_node *ipv4_routes;
    struct net_nexthop_node *nexthops;
    struct netns_ipv6 ipv6;
    struct netns_ipv4 ipv4;
    uint64_t udp_loopback_bytes;
    uint64_t udp_loopback_packets;
    struct net_arp_cache *arp;
    struct net *retired_next;
    uint32_t tcp_orphans; /* Protocol-owned sockets with no namespace reference. */
};

/** @brief Retain a live network identity without allocating or taking locks.
 * @param ns Borrowed namespace, nullable for the permanent initial namespace.
 * @return The same pointer with one additional owned reference.
 */
struct net *get_net(struct net *ns);

/** @brief Release a network identity, protocol state, interfaces and user owner.
 * @param ns Owned reference, nullable for the permanent initial namespace.
 * Does not acquire scheduler or network locks or access task state.
 */
void put_net(struct net *ns);

/** @brief Remove retired namespaces' paired links under execution ownership. */
void net_namespace_reap(void);

/** @brief Release protocol-owned TCP sockets from a retired namespace. */
void net_tcp_namespace_exit(struct net *ns);


#define __net_init
#define __net_exit
#define __net_initdata
#define __net_initconst
#define __net_exit_p(func) (func)

extern struct list_head net_namespace_list;
extern struct rw_semaphore net_rwsem;
#define for_each_net(net) list_for_each_entry(net, &net_namespace_list, list)
#define for_each_net_rcu(net) list_for_each_entry_rcu(net, &net_namespace_list, list)
#define for_each_net_reverse(net) list_for_each_entry_reverse(net, &net_namespace_list, list)
static inline bool net_eq(const struct net *a, const struct net *b) { return a == b; }
static inline int check_net(const struct net *net) { return net && refcount_read(&net->ns.count); }
static inline struct net *maybe_get_net(struct net *net)
{
    return net && refcount_inc_not_zero(&net->ns.count) ? net : NULL;
}

/** @brief Per-network subsystem and device lifetime callbacks. */
struct pernet_operations {
    struct list_head list;
    int (*init)(struct net *net);
    void (*pre_exit)(struct net *net);
    void (*exit)(struct net *net);
    void (*exit_batch)(struct list_head *net_exit_list);
    void (*exit_batch_rtnl)(struct list_head *net_exit_list, struct list_head *dev_kill_list);
    unsigned int * const id;
    const size_t size;
};

/** @brief Initialize every existing net and all subsequently created ones. */
int register_pernet_subsys(struct pernet_operations *ops);
void unregister_pernet_subsys(struct pernet_operations *ops);
int register_pernet_device(struct pernet_operations *ops);
void unregister_pernet_device(struct pernet_operations *ops);
void net_ns_barrier(void);
struct net *copy_net_ns(unsigned long flags, struct user_namespace *user_ns, struct net *old_net);

#define register_net_sysctl(net, path, table) register_net_sysctl_sz(net, path, table, ARRAY_SIZE(table))
#ifdef CONFIG_PROC_SYSCTL
int net_sysctl_init(void);
struct ctl_table_header *register_net_sysctl_sz(struct net *net, const char *path,
                                               struct ctl_table *table, size_t size);
void unregister_net_sysctl_table(struct ctl_table_header *header);
#else
static inline int net_sysctl_init(void) { return 0; }
static inline struct ctl_table_header *register_net_sysctl_sz(struct net *net, const char *path,
                                                               struct ctl_table *table, size_t size)
{
    (void)net; (void)path; (void)table; (void)size; return NULL;
}
static inline void unregister_net_sysctl_table(struct ctl_table_header *header) { (void)header; }
#endif

#endif
