/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_UAPI_LINUX_IN_H
#define RELIEFNT_UAPI_LINUX_IN_H

#include <linux/socket.h>

/* Linux IPv4 socket ABI. Address fields use network byte order. */
struct in_addr { uint32_t s_addr; };
struct ip_mreq { struct in_addr imr_multiaddr, imr_interface; };
struct ip_mreqn {
    struct in_addr imr_multiaddr, imr_address;
    int32_t imr_ifindex;
};
struct in_pktinfo {
    int32_t ipi_ifindex;
    struct in_addr ipi_spec_dst, ipi_addr;
};

#define IPPROTO_IP 0
#define IPPROTO_ICMP 1
#define SOL_IP 0
#define IP_TOS 1
#define IP_TTL 2
#define IP_PKTINFO 8
#define IP_MTU_DISCOVER 10
#define IP_RECVERR 11
#define IP_RECVTTL 12
#define IP_FREEBIND 15
#define IP_MULTICAST_IF 32
#define IP_MULTICAST_TTL 33
#define IP_MULTICAST_LOOP 34
#define IP_ADD_MEMBERSHIP 35
#define IP_DROP_MEMBERSHIP 36
#define IP_MULTICAST_ALL 49
#define IP_UNICAST_IF 50
#define IP_PMTUDISC_DONT 0
#define IP_PMTUDISC_WANT 1
#define IP_PMTUDISC_DO 2
#define IP_PMTUDISC_PROBE 3
#define IP_PMTUDISC_INTERFACE 4
#define IP_PMTUDISC_OMIT 5

_Static_assert(sizeof(struct ip_mreq) == 8, "Linux ip_mreq size");
_Static_assert(sizeof(struct ip_mreqn) == 12, "Linux ip_mreqn size");
_Static_assert(sizeof(struct in_pktinfo) == 12, "Linux in_pktinfo size");

#endif
