/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _NETNS_IPV4_H
#define _NETNS_IPV4_H
#include <linux/seqlock.h>
#include <linux/uidgid.h>

struct local_ports {
    u32 range;
    bool warned;
};
struct ping_group_range {
    seqlock_t lock;
    kgid_t range[2];
};
struct netns_ipv4 {
    struct ctl_table_header *ipv4_hdr;
    struct local_ports ip_local_ports;
    u8 sysctl_ip_nonlocal_bind;
    struct ping_group_range ping_group_range;
    unsigned long *sysctl_local_reserved_ports;
    int sysctl_ip_prot_sock;
};
#endif
