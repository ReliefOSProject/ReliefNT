/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/sysctl.h>

#ifdef CONFIG_PROC_SYSCTL
struct addrconf_sysctl_table {
    struct ctl_table entries[NET_IPV6_CONTROL_COUNT];
    struct net *net;
    unsigned int ifindex;
};

static int addrconf_sysctl(const struct ctl_table *entry, int write, void *buffer,
                           size_t *lenp, loff_t *pos)
{
    const struct addrconf_sysctl_table *table = entry->extra1;
    enum net_ipv6_control control = entry - table->entries;
    struct net *ns = table->net == &init_net ? NULL : table->net;
    int value;
    int err = net_ipv6_control_get(ns, table->ifindex, control, &value);
    if (err) return err;
    struct ctl_table tmp = { .data = &value, .maxlen = sizeof(value) };
    err = proc_dointvec(&tmp, write, buffer, lenp, pos);
    if (err || !write) return err;
    return net_ipv6_control_set(ns, table->ifindex, control, value);
}

static const char *const devconf_names[NET_IPV6_CONTROL_COUNT] = {
    [NET_IPV6_DISABLE] = "disable_ipv6",
    [NET_IPV6_ACCEPT_RA] = "accept_ra",
    [NET_IPV6_HOP_LIMIT] = "hop_limit",
    [NET_IPV6_ADDR_GEN_MODE] = "addr_gen_mode",
    [NET_IPV6_USE_TEMPADDR] = "use_tempaddr",
};

/** @brief Register a complete IPv6 policy directory before publishing the link. */
int addrconf_sysctl_register(struct net *net, const char *name, unsigned int ifindex,
                             struct ctl_table_header **out)
{
    char path[sizeof("net/ipv6/conf/") + NET_IF_NAME_LEN];
    if (!net) net = &init_net;
    if (!net->ipv6.devconf_all) return 0;
    if (snprintf(path, sizeof(path), "net/ipv6/conf/%s", name) >= (int)sizeof(path))
        return -ENAMETOOLONG;
    struct addrconf_sysctl_table *table = kzalloc(sizeof(*table), GFP_KERNEL);
    if (!table) return -ENOMEM;
    table->net = net;
    table->ifindex = ifindex;
    for (size_t i = 0; i < ARRAY_SIZE(table->entries); ++i) {
        table->entries[i] = (struct ctl_table) {
            .procname = devconf_names[i], .mode = 0644, .maxlen = sizeof(int),
            .proc_handler = addrconf_sysctl, .extra1 = table,
        };
    }
    *out = register_net_sysctl(net, path, table->entries);
    if (*out) return 0;
    kfree(table);
    return -ENOMEM;
}

void addrconf_sysctl_unregister(struct ctl_table_header **slot)
{
    struct ctl_table_header *head = *slot;
    if (!head) return;
    *slot = NULL;
    const struct ctl_table *table = head->ctl_table_arg;
    unregister_net_sysctl_table(head);
    kfree(table);
}
#endif

static void __net_exit addrconf_exit_net(struct net *net)
{
    struct net_interface *iface;
    for (iface = net->interfaces; iface; iface = iface->next)
        addrconf_sysctl_unregister(&iface->ipv6_sysctl);
    addrconf_sysctl_unregister(&net->loopback.ipv6_sysctl);
    addrconf_sysctl_unregister(&net->ipv6.devconf_dflt->sysctl_header);
    addrconf_sysctl_unregister(&net->ipv6.devconf_all->sysctl_header);
    net->ipv6.devconf_dflt = net->ipv6.devconf_all = NULL;
}

static int __net_init addrconf_init_net(struct net *net)
{
    struct net_ipv6_state *state = net_ipv6_state_get(net);
    net->ipv6.devconf_all = &state->all;
    net->ipv6.devconf_dflt = &state->defaults;
    int ret = addrconf_sysctl_register(net, "all", NET_IPV6_CONF_ALL, &state->all.sysctl_header);
    if (!ret)
        ret = addrconf_sysctl_register(net, "default", NET_IPV6_CONF_DEFAULT,
                                       &state->defaults.sysctl_header);
    for (u32 i = net_interface_next(net, 0); !ret && i; i = net_interface_next(net, i)) {
        struct net_interface *iface = net_interface_get(net, i);
        char name[NET_IF_NAME_LEN];
        if (iface && net_interface_name(net, i, name))
            ret = addrconf_sysctl_register(net, name, i, &iface->ipv6_sysctl);
    }
    if (ret) addrconf_exit_net(net);
    return ret;
}

static struct pernet_operations addrconf_ops = {
    .init = addrconf_init_net, .exit = addrconf_exit_net,
};

static int __init addrconf_init(void)
{
    return register_pernet_subsys(&addrconf_ops);
}
subsys_initcall(addrconf_init);
