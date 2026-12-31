/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdlib.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <net/net_namespace.h>
#include <reliefnt/net_interface.h>

/* These fixtures execute protocol code serially and have no RCU readers. */
void rcu_barrier(void) {}
void synchronize_rcu(void) {}

void kvfree_call_rcu(struct rcu_head *head, void *ptr)
{
    (void)head;
    kfree(ptr);
}

void rtnl_lock(void) { abort(); }
void rtnl_unlock(void) { abort(); }
void unregister_netdevice_many(struct list_head *head) { (void)head; abort(); }

void down_read(struct rw_semaphore *sem)
{
    assert(atomic_read(&sem->count) >= 0);
    atomic_inc(&sem->count);
}

void up_read(struct rw_semaphore *sem)
{
    assert(atomic_read(&sem->count) > 0);
    atomic_dec(&sem->count);
}

void down_write(struct rw_semaphore *sem)
{
    assert(atomic_read(&sem->count) == 0);
    atomic_set(&sem->count, -1);
}

void up_write(struct rw_semaphore *sem)
{
    assert(atomic_read(&sem->count) == -1);
    atomic_set(&sem->count, 0);
}

void net_tcp_namespace_exit(struct net *net)
{
    (void)net;
    abort();
}

#ifdef RELIEFNT_TEST_NO_VETH
int net_veth_delete(struct net_interface *iface)
{
    (void)iface;
    abort();
}
#endif
