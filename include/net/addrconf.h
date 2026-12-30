/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _NET_ADDRCONF_H
#define _NET_ADDRCONF_H
#include <linux/ipv6.h>

struct net;

#ifdef CONFIG_PROC_SYSCTL
int addrconf_sysctl_register(struct net *net, const char *name, unsigned int ifindex,
                             struct ctl_table_header **out);
void addrconf_sysctl_unregister(struct ctl_table_header **slot);
#else
static inline int addrconf_sysctl_register(struct net *net, const char *name, unsigned int ifindex,
                                           struct ctl_table_header **out)
{
    (void)net; (void)name; (void)ifindex; (void)out;
    return 0;
}
static inline void addrconf_sysctl_unregister(struct ctl_table_header **slot) { (void)slot; }
#endif
#endif
