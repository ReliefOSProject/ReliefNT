/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/export.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/netdevice.h>
#include <linux/nsproxy.h>
#include <linux/proc_ns.h>
#include <linux/rtnetlink.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <net/netns/generic.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_nexthop.h>
#include <linux/user_namespace.h>
#include <reliefnt/heap.h>

struct net init_net = {
    .dev_base_head = LIST_HEAD_INIT(init_net.dev_base_head), .ifindex = NET_IF_LOOPBACK,
    .ns = { .count = REFCOUNT_INIT(2), .ops = &netns_operations },
    .list = { &net_namespace_list, &net_namespace_list },
    .loopback = { .index = NET_IF_LOOPBACK, .up = true,
                  .config = { .local_ip = 0x7f000001u, .subnet_mask = 0xff000000u } },
};
EXPORT_SYMBOL(init_net);

struct list_head net_namespace_list = { &init_net.list, &init_net.list };
EXPORT_SYMBOL_GPL(net_namespace_list);
DECLARE_RWSEM(net_rwsem);
EXPORT_SYMBOL_GPL(net_rwsem);

static struct net *retired_namespaces;
static DECLARE_RWSEM(pernet_ops_rwsem);
static LIST_HEAD(pernet_list);
static struct list_head *first_device = &pernet_list;
static DEFINE_IDA(net_generic_ids);
#define MIN_PERNET_OPS_ID ((sizeof(struct net_generic) + sizeof(void *) - 1) / sizeof(void *))

/* Grow pernet storage under pernet_ops_rwsem. Readers borrow each slot
 * through net_generic(), so old pointers survive a concurrent resize. */
static int net_assign_generic(struct net *net, unsigned int id, void *data)
{
    struct net_generic *old = net->gen;
    if (old && id < old->s.len) {
        old->ptr[id] = data;
        return 0;
    }
    unsigned int len = id + 1 < 13 ? 13 : id + 1;
    struct net_generic *ng = kcalloc(len, sizeof(void *), GFP_KERNEL);
    if (!ng) return -ENOMEM;
    ng->s.len = len;
    if (old)
        for (unsigned int i = MIN_PERNET_OPS_ID; i < old->s.len; i++)
            ng->ptr[i] = old->ptr[i];
    ng->ptr[id] = data;
    rcu_assign_pointer(net->gen, ng);
    kfree_rcu(old, s.rcu);
    return 0;
}

static void ops_free(struct pernet_operations *ops, struct net *net)
{
    if (!ops->id) return;
    void *data = net->gen->ptr[*ops->id];
    net->gen->ptr[*ops->id] = NULL;
    kfree(data);
}

static int ops_init(struct pernet_operations *ops, struct net *net)
{
    if (ops->id) {
        void *data = kzalloc(ops->size, GFP_KERNEL);
        if (!data) return -ENOMEM;
        int err = net_assign_generic(net, *ops->id, data);
        if (err) {
            kfree(data);
            return err;
        }
    }
    int err = ops->init ? ops->init(net) : 0;
    if (err) ops_free(ops, net);
    return err;
}

/* Iterate exactly the initialized prefix, in reverse. The namespace list
 * is stable during callbacks and all state remains live through exit_batch. */
static void ops_undo_list(struct list_head *first, struct list_head *end, struct list_head *nets)
{
    struct list_head *p;
    struct net *net;
    bool need_rtnl = false;
    if (list_empty(nets)) return;
    for (p = end->prev; p != first; p = p->prev) {
        struct pernet_operations *ops = list_entry(p, struct pernet_operations, list);
        if (ops->pre_exit)
            list_for_each_entry(net, nets, exit_list) ops->pre_exit(net);
        if (ops->exit_batch_rtnl) need_rtnl = true;
    }
    synchronize_rcu();
    if (need_rtnl) {
        LIST_HEAD(kill_list);
        rtnl_lock();
        for (p = end->prev; p != first; p = p->prev) {
            struct pernet_operations *ops = list_entry(p, struct pernet_operations, list);
            if (ops->exit_batch_rtnl) ops->exit_batch_rtnl(nets, &kill_list);
        }
        unregister_netdevice_many(&kill_list);
        rtnl_unlock();
    }
    for (p = end->prev; p != first; p = p->prev) {
        struct pernet_operations *ops = list_entry(p, struct pernet_operations, list);
        if (ops->exit)
            list_for_each_entry(net, nets, exit_list) ops->exit(net);
        if (ops->exit_batch) ops->exit_batch(nets);
    }
    for (p = end->prev; p != first; p = p->prev) {
        struct pernet_operations *ops = list_entry(p, struct pernet_operations, list);
        list_for_each_entry(net, nets, exit_list) ops_free(ops, net);
    }
}

static void unlink_exit_list(struct list_head *nets)
{
    while (!list_empty(nets)) list_del_init(nets->next);
}

static int register_pernet_operations(struct pernet_operations *ops, bool device)
{
    int rc = 0;
    struct net *net;
    LIST_HEAD(done);
    if (!ops || !!ops->id != !!ops->size) return -EINVAL;
    down_write(&pernet_ops_rwsem);
    if (ops->id) {
        int id = ida_alloc_min(&net_generic_ids, MIN_PERNET_OPS_ID, GFP_KERNEL);
        if (id < 0) { rc = id; goto out; }
        *ops->id = id;
    }
    list_add_tail(&ops->list, device ? &pernet_list : first_device);
    for_each_net(net) {
        rc = ops_init(ops, net);
        if (rc) {
            ops_undo_list(ops->list.prev, ops->list.next, &done);
            list_del_init(&ops->list);
            if (ops->id) ida_free(&net_generic_ids, *ops->id);
            goto out;
        }
        list_add_tail(&net->exit_list, &done);
    }
    if (device && first_device == &pernet_list) first_device = &ops->list;
out:
    unlink_exit_list(&done);
    up_write(&pernet_ops_rwsem);
    return rc;
}

static void unregister_pernet_operations(struct pernet_operations *ops)
{
    LIST_HEAD(nets);
    struct net *net;
    down_write(&pernet_ops_rwsem);
    for_each_net(net) list_add_tail(&net->exit_list, &nets);
    ops_undo_list(ops->list.prev, ops->list.next, &nets);
    if (first_device == &ops->list) first_device = ops->list.next;
    list_del_init(&ops->list);
    unlink_exit_list(&nets);
    rcu_barrier();
    if (ops->id) ida_free(&net_generic_ids, *ops->id);
    up_write(&pernet_ops_rwsem);
}

int register_pernet_subsys(struct pernet_operations *ops)
{
    return register_pernet_operations(ops, false);
}
EXPORT_SYMBOL_GPL(register_pernet_subsys);
int register_pernet_device(struct pernet_operations *ops)
{
    return register_pernet_operations(ops, true);
}
EXPORT_SYMBOL_GPL(register_pernet_device);
void unregister_pernet_subsys(struct pernet_operations *ops)
{
    unregister_pernet_operations(ops);
}
EXPORT_SYMBOL_GPL(unregister_pernet_subsys);
void unregister_pernet_device(struct pernet_operations *ops)
{
    unregister_pernet_operations(ops);
}
EXPORT_SYMBOL_GPL(unregister_pernet_device);

void net_ns_barrier(void)
{
    down_write(&pernet_ops_rwsem);
    up_write(&pernet_ops_rwsem);
}
EXPORT_SYMBOL(net_ns_barrier);

static void net_free(struct net *net)
{
    while (net->ipv4_routes) {
        struct net_ipv4_route_node *route = net->ipv4_routes;
        net->ipv4_routes = route->next;
        kernel_free(route);
    }
    while (net->nexthops) {
        struct net_nexthop_node *entry = net->nexthops;
        net->nexthops = entry->next;
        kernel_free(entry);
    }
    if (net->ipv6.state) net_ipv6_state_destroy(net->ipv6.state);
    kernel_free(net->arp);
    kfree(net->gen);
    put_user_ns(net->user_ns);
    ns_free_inum(&net->ns);
    kfree(net);
}

/** @brief Initialize the namespace privately before publishing it to RCU readers. */
struct net *copy_net_ns(unsigned long flags, struct user_namespace *user_ns, struct net *old_net)
{
    if (!(flags & CLONE_NEWNET)) return get_net(old_net);
    struct net *net = kzalloc(sizeof(*net), GFP_KERNEL);
    if (!net) return ERR_PTR(-ENOMEM);
    int err = ns_alloc_inum(&net->ns);
    if (err) { kfree(net); return ERR_PTR(err); }
    net->ns.ops = &netns_operations;
    refcount_set(&net->ns.count, 1);
    net->user_ns = get_user_ns(user_ns);
    net->ifindex = net->loopback.index = NET_IF_LOOPBACK;
    INIT_LIST_HEAD(&net->dev_base_head);
    net->ipv6.state = net_ipv6_state_create(net);
    if (!net->ipv6.state) { net_free(net); return ERR_PTR(-ENOMEM); }

    struct pernet_operations *ops;
    down_read(&pernet_ops_rwsem);
    list_for_each_entry(ops, &pernet_list, list) {
        err = ops_init(ops, net);
        if (err) {
            LIST_HEAD(nets);
            list_add_tail(&net->exit_list, &nets);
            ops_undo_list(&pernet_list, &ops->list, &nets);
            up_read(&pernet_ops_rwsem);
            net_free(net);
            return ERR_PTR(err);
        }
    }
    down_write(&net_rwsem);
    list_add_tail_rcu(&net->list, &net_namespace_list);
    up_write(&net_rwsem);
    up_read(&pernet_ops_rwsem);
    return net;
}

/** @copydoc get_net */
struct net *get_net(struct net *net)
{
    if (net) refcount_inc(&net->ns.count);
    return net;
}
EXPORT_SYMBOL(get_net);

/** @copydoc put_net */
void put_net(struct net *net)
{
    if (!net || !refcount_dec_and_test(&net->ns.count)) return;
    /* The last reference may disappear under the scheduler spinlock. */
    struct net *head = __atomic_load_n(&retired_namespaces, __ATOMIC_RELAXED);
    do {
        net->retired_next = head;
    } while (!__atomic_compare_exchange_n(&retired_namespaces, &head, net, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}
EXPORT_SYMBOL(put_net);

void net_namespace_reap(void)
{
    struct net *net = __atomic_exchange_n(&retired_namespaces, NULL, __ATOMIC_ACQUIRE);
    if (!net) return;
    LIST_HEAD(nets);
    down_read(&pernet_ops_rwsem);
    down_write(&net_rwsem);
    while (net) {
        list_del_rcu(&net->list);
        list_add_tail(&net->exit_list, &nets);
        net = net->retired_next;
    }
    up_write(&net_rwsem);
    list_for_each_entry(net, &nets, exit_list) {
        if (net->tcp_orphans) net_tcp_namespace_exit(net);
        while (net->interfaces) (void)net_veth_delete(net->interfaces);
    }
    ops_undo_list(&pernet_list, &pernet_list, &nets);
    up_read(&pernet_ops_rwsem);
    rcu_barrier();
    while (!list_empty(&nets)) {
        net = list_first_entry(&nets, struct net, exit_list);
        list_del(&net->exit_list);
        net_free(net);
    }
}

static struct ns_common *netns_get(struct task_struct *task)
{
    struct net *net = NULL;
    task_lock(task);
    if (task->nsproxy) net = get_net(task->nsproxy->net_ns ? task->nsproxy->net_ns : &init_net);
    task_unlock(task);
    return net ? &net->ns : NULL;
}

static void netns_put(struct ns_common *ns)
{
    put_net(container_of(ns, struct net, ns));
}

static int netns_install(struct nsset *set, struct ns_common *ns)
{
    struct net *net = container_of(ns, struct net, ns);
    struct task_struct *task = sched_current_task();
    if (!task || !task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
        !task_ns_capable(task, net->user_ns, CAP_SYS_ADMIN))
        return -EPERM;
    struct net *old = set->nsproxy->net_ns;
    set->nsproxy->net_ns = get_net(net == &init_net ? NULL : net);
    put_net(old);
    return 0;
}

static struct user_namespace *netns_owner(struct ns_common *ns)
{
    return container_of(ns, struct net, ns)->user_ns;
}

const struct proc_ns_operations netns_operations = {
    .name = "net", .type = CLONE_NEWNET, .get = netns_get, .put = netns_put,
    .owner = netns_owner, .install = netns_install,
};

static int __init net_ns_init(void)
{
    int rc = ns_alloc_inum(&init_net.ns);
    return rc ? rc : net_sysctl_init();
}
core_initcall(net_ns_init);
