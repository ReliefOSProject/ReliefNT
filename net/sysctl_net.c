/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/capability.h>
#include <linux/export.h>
#include <linux/sched.h>
#include <net/net_namespace.h>

static struct ctl_table_set *net_ctl_lookup(struct ctl_table_root *root)
{
    struct task_struct *task = sched_current_task();
    struct net *net = task && task->nsproxy && task->nsproxy->net_ns ? task->nsproxy->net_ns : &init_net;
    (void)root;
    return &net->sysctls;
}

static int is_seen(struct ctl_table_set *set)
{
    return net_ctl_lookup(NULL) == set;
}

static int net_ctl_permissions(struct ctl_table_header *head, const struct ctl_table *table)
{
    struct net *net = container_of(head->set, struct net, sysctls);
    if (!ns_capable(net->user_ns, CAP_NET_ADMIN)) return table->mode;
    unsigned int owner = (table->mode >> 6) & 7;
    return owner * 0111;
}

static void net_ctl_set_ownership(struct ctl_table_header *head, kuid_t *uid, kgid_t *gid)
{
    struct net *net = container_of(head->set, struct net, sysctls);
    kuid_t u = make_kuid(net->user_ns, 0);
    kgid_t g = make_kgid(net->user_ns, 0);
    if (uid_valid(u)) *uid = u;
    if (gid_valid(g)) *gid = g;
}

static struct ctl_table_root net_sysctl_root = {
    .lookup = net_ctl_lookup, .permissions = net_ctl_permissions,
    .set_ownership = net_ctl_set_ownership,
};

static int __net_init sysctl_net_init(struct net *net)
{
    setup_sysctl_set(&net->sysctls, &net_sysctl_root, is_seen);
    return 0;
}

static void __net_exit sysctl_net_exit(struct net *net)
{
    retire_sysctl_set(&net->sysctls);
}

static struct pernet_operations sysctl_pernet_ops = {
    .init = sysctl_net_init, .exit = sysctl_net_exit,
};

int net_sysctl_init(void)
{
    return register_pernet_subsys(&sysctl_pernet_ops);
}

/** @brief Register a table visible in the selected net namespace only. */
struct ctl_table_header *register_net_sysctl_sz(struct net *net, const char *path,
                                               struct ctl_table *table, size_t size)
{
    if (!net || !path || (!table && size)) return NULL;
    return __register_sysctl_table(&net->sysctls, path, table, size);
}
EXPORT_SYMBOL_GPL(register_net_sysctl_sz);

void unregister_net_sysctl_table(struct ctl_table_header *header)
{
    unregister_sysctl_table(header);
}
EXPORT_SYMBOL_GPL(unregister_net_sysctl_table);
