/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/bitmap.h>
#include <linux/cred.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/sysctl.h>
#include <net/ip.h>

#ifdef CONFIG_PROC_SYSCTL
static int port_max = 65535;
static unsigned long group_max = UINT32_MAX;

static int ipv4_local_port_range(const struct ctl_table *table, int write, void *buffer,
                                 size_t *lenp, loff_t *pos)
{
    struct net *net = container_of(table->data, struct net, ipv4.ip_local_ports);
    int range[2];
    struct ctl_table tmp = { .data = range, .maxlen = sizeof(range),
                             .extra1 = SYSCTL_ONE, .extra2 = &port_max };
    inet_get_local_port_range(net, &range[0], &range[1]);
    int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, pos);
    if (ret || !write) return ret;
    if (range[1] < range[0] || range[0] < READ_ONCE(net->ipv4.sysctl_ip_prot_sock))
        return -EINVAL;
    WRITE_ONCE(net->ipv4.ip_local_ports.range, (u32)range[1] << 16 | range[0]);
    return 0;
}

static int ipv4_privileged_ports(const struct ctl_table *table, int write, void *buffer,
                                  size_t *lenp, loff_t *pos)
{
    struct net *net = container_of(table->data, struct net, ipv4.sysctl_ip_prot_sock);
    int start = READ_ONCE(net->ipv4.sysctl_ip_prot_sock);
    int low, high;
    struct ctl_table tmp = { .data = &start, .maxlen = sizeof(start), .extra1 = SYSCTL_ZERO };
    int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, pos);
    if (ret || !write) return ret;
    inet_get_local_port_range(net, &low, &high);
    if (start > low) return -EINVAL;
    WRITE_ONCE(net->ipv4.sysctl_ip_prot_sock, start);
    return 0;
}

static int ipv4_ping_group_range(const struct ctl_table *table, int write, void *buffer,
                                 size_t *lenp, loff_t *pos)
{
    struct net *net = container_of(table->data, struct net, ipv4.ping_group_range);
    struct user_namespace *user_ns = current_user_ns();
    struct ping_group_range *range = table->data;
    kgid_t low, high;
    inet_get_ping_group_range_net(net, &low, &high);
    unsigned long gids[] = { from_kgid_munged(user_ns, low), from_kgid_munged(user_ns, high) };
    struct ctl_table tmp = { .data = gids, .maxlen = sizeof(gids), .extra2 = &group_max };
    int ret = proc_doulongvec_minmax(&tmp, write, buffer, lenp, pos);
    if (ret || !write) return ret;
    low = make_kgid(user_ns, gids[0]);
    high = make_kgid(user_ns, gids[1]);
    if (!gid_valid(low) || !gid_valid(high)) return -EINVAL;
    if (gids[1] < gids[0] || gid_lt(high, low)) {
        low = KGIDT_INIT(1);
        high = GLOBAL_ROOT_GID;
    }
    write_seqlock(&range->lock);
    range->range[0] = low;
    range->range[1] = high;
    write_sequnlock(&range->lock);
    return 0;
}
#endif

static int __net_init ipv4_sysctl_init_net(struct net *net)
{
    struct netns_ipv4 *ip = &net->ipv4;
    ip->ip_local_ports.range = (60999U << 16) | 32768;
    ip->sysctl_ip_prot_sock = 1024;
    seqlock_init(&ip->ping_group_range.lock);
    ip->ping_group_range.range[0] = KGIDT_INIT(1);
    ip->ping_group_range.range[1] = GLOBAL_ROOT_GID;
#ifdef CONFIG_PROC_SYSCTL
    ip->sysctl_local_reserved_ports = bitmap_zalloc(65536, GFP_KERNEL);
    if (!ip->sysctl_local_reserved_ports) return -ENOMEM;
    struct ctl_table table[] = {
        { .procname = "ip_local_port_range", .data = &ip->ip_local_ports, .maxlen = sizeof(int[2]),
          .mode = 0644, .proc_handler = ipv4_local_port_range },
        { .procname = "ip_unprivileged_port_start", .data = &ip->sysctl_ip_prot_sock,
          .maxlen = sizeof(int), .mode = 0644, .proc_handler = ipv4_privileged_ports },
        { .procname = "ip_local_reserved_ports", .data = &ip->sysctl_local_reserved_ports,
          .maxlen = 65536, .mode = 0644, .proc_handler = proc_do_large_bitmap },
        { .procname = "ip_nonlocal_bind", .data = &ip->sysctl_ip_nonlocal_bind,
          .maxlen = sizeof(u8), .mode = 0644, .proc_handler = proc_dou8vec_minmax,
          .extra1 = SYSCTL_ZERO, .extra2 = SYSCTL_ONE },
        { .procname = "ping_group_range", .data = &ip->ping_group_range,
          .maxlen = sizeof(ip->ping_group_range.range), .mode = 0644,
          .proc_handler = ipv4_ping_group_range },
    };
    struct ctl_table *copy = kmemdup(table, sizeof(table), GFP_KERNEL);
    if (copy)
        ip->ipv4_hdr = register_net_sysctl_sz(net, "net/ipv4", copy, ARRAY_SIZE(table));
    if (!ip->ipv4_hdr) {
        kfree(copy);
        bitmap_free(ip->sysctl_local_reserved_ports);
        ip->sysctl_local_reserved_ports = NULL;
        return -ENOMEM;
    }
#endif
    return 0;
}

static void __net_exit ipv4_sysctl_exit_net(struct net *net)
{
#ifdef CONFIG_PROC_SYSCTL
    struct ctl_table_header *head = net->ipv4.ipv4_hdr;
    const struct ctl_table *table = head->ctl_table_arg;
    unregister_net_sysctl_table(head);
    kfree(table);
    bitmap_free(net->ipv4.sysctl_local_reserved_ports);
#else
    (void)net;
#endif
}

static struct pernet_operations ipv4_sysctl_ops = {
    .init = ipv4_sysctl_init_net, .exit = ipv4_sysctl_exit_net,
};

static int __init sysctl_ipv4_init(void)
{
    return register_pernet_subsys(&ipv4_sysctl_ops);
}
subsys_initcall(sysctl_ipv4_init);
