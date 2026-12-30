#ifndef RELIEFOS_UAPI_LINUX_IF_H
#define RELIEFOS_UAPI_LINUX_IF_H
#include <linux/socket.h>
#include <linux/sockios.h>
#define IFNAMSIZ 16
#define IFF_UP 0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK 0x8
#define IFF_RUNNING 0x40
#define IFF_MULTICAST 0x1000
/* Native x86-64 Linux v6.12 ifreq/ifconf layouts. */
struct ifmap {
    unsigned long mem_start, mem_end;
    unsigned short base_addr;
    unsigned char irq, dma, port;
};
struct ifreq {
    char ifr_name[IFNAMSIZ];
    union {
        struct sockaddr ifr_addr, ifr_dstaddr, ifr_broadaddr, ifr_netmask, ifr_hwaddr;
        int16_t ifr_flags;
        int32_t ifr_ifindex, ifr_metric, ifr_mtu, ifr_qlen;
        char ifr_slave[IFNAMSIZ], ifr_newname[IFNAMSIZ];
        char *ifr_data;
        struct ifmap ifr_map;
        union { struct sockaddr addr; int32_t value; int16_t flags; uint8_t pad[24]; } data;
    };
};
struct ifconf {
    int32_t ifc_len;
    union { char *ifc_buf; struct ifreq *ifc_req; };
};
struct rtentry {
    uint64_t rt_pad1;
    struct sockaddr rt_dst, rt_gateway, rt_genmask;
    uint16_t rt_flags;
    int16_t rt_pad2;
    uint64_t rt_pad3, rt_pad4;
    int16_t rt_metric;
    uint64_t rt_dev, rt_mtu, rt_window;
    uint16_t rt_irtt;
};
#ifdef __cplusplus
#define __RN_NET_STATIC_ASSERT static_assert
#else
#define __RN_NET_STATIC_ASSERT _Static_assert
#endif
__RN_NET_STATIC_ASSERT(sizeof(struct ifreq) == 40, "Linux native ifreq");
__RN_NET_STATIC_ASSERT(sizeof(struct ifconf) == 16, "Linux native ifconf");
__RN_NET_STATIC_ASSERT(sizeof(struct rtentry) == 120, "Linux native rtentry");
#undef __RN_NET_STATIC_ASSERT
#endif
