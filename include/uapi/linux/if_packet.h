#ifndef RELIEFOS_UAPI_LINUX_IF_PACKET_H
#define RELIEFOS_UAPI_LINUX_IF_PACKET_H
#include <linux/types.h>
/* Linux v6.12 native sockaddr_ll layout; protocol is in network byte order. */
struct sockaddr_ll {
    uint16_t sll_family, sll_protocol;
    int32_t sll_ifindex;
    uint16_t sll_hatype;
    uint8_t sll_pkttype, sll_halen;
    uint8_t sll_addr[8];
};
#define PACKET_HOST 0
#define PACKET_BROADCAST 1
#define PACKET_MULTICAST 2
#define PACKET_OTHERHOST 3
#define PACKET_OUTGOING 4

#define PACKET_ADD_MEMBERSHIP 1
#define PACKET_DROP_MEMBERSHIP 2
#define PACKET_AUXDATA 8
#define PACKET_MR_MULTICAST 0
#define PACKET_MR_PROMISC 1
#define PACKET_MR_ALLMULTI 2
#define TP_STATUS_USER 1u

struct packet_mreq {
    int32_t mr_ifindex;
    uint16_t mr_type, mr_alen;
    uint8_t mr_address[8];
};

struct tpacket_auxdata {
    uint32_t tp_status, tp_len, tp_snaplen;
    uint16_t tp_mac, tp_net, tp_vlan_tci, tp_vlan_tpid;
};
_Static_assert(sizeof(struct packet_mreq) == 16, "Linux packet_mreq size");
_Static_assert(sizeof(struct tpacket_auxdata) == 20, "Linux tpacket_auxdata size");
#endif
