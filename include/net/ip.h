/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _IP_H
#define _IP_H
#include <linux/bitops.h>
#include <linux/compiler.h>
#include <net/net_namespace.h>

/** @brief Read both inclusive bounds from the same packed range. */
static inline void inet_get_local_port_range(const struct net *net, int *low, int *high)
{
    u32 range = READ_ONCE(net->ipv4.ip_local_ports.range);
    *low = range & 65535;
    *high = range >> 16;
}
static inline bool inet_is_local_reserved_port(struct net *net, unsigned short port)
{
    return net->ipv4.sysctl_local_reserved_ports &&
           test_bit(port, net->ipv4.sysctl_local_reserved_ports);
}
static inline bool inet_port_requires_bind_service(struct net *net, unsigned short port)
{
    return port < READ_ONCE(net->ipv4.sysctl_ip_prot_sock);
}
static inline void inet_get_ping_group_range_net(const struct net *net, kgid_t *low, kgid_t *high)
{
    const struct ping_group_range *range = &net->ipv4.ping_group_range;
    unsigned int seq;
    do {
        seq = read_seqbegin(&range->lock);
        *low = range->range[0];
        *high = range->range[1];
    } while (read_seqretry(&range->lock, seq));
}
#endif
