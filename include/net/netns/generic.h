/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _NETNS_GENERIC_H
#define _NETNS_GENERIC_H
#include <net/net_namespace.h>

/** @brief RCU-published slots indexed by registered pernet subsystem IDs. */
struct net_generic {
    union {
        struct { unsigned int len; struct rcu_head rcu; } s;
        void *ptr[0];
    };
};

/** @brief Borrow the subsystem state until its namespace exit callback. */
static inline void *net_generic(const struct net *net, unsigned int id)
{
    rcu_read_lock();
    struct net_generic *ng = rcu_dereference(net->gen);
    void *ptr = ng && id < ng->s.len ? ng->ptr[id] : NULL;
    rcu_read_unlock();
    return ptr;
}
#endif
