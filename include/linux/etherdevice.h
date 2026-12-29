/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_ETHERDEVICE_H
#define RELIEFNT_LINUX_ETHERDEVICE_H
#include <linux/netdevice.h>
#define ETH_ALEN 6
#define ETH_HLEN 14
#define ETH_ZLEN 60
#define ETH_DATA_LEN 1500
#define ETH_FRAME_LEN 1514
#define ETH_FCS_LEN 4
struct ethhdr {
    unsigned char h_dest[ETH_ALEN], h_source[ETH_ALEN];
    __be16 h_proto;
} __attribute__((packed));
static inline struct ethhdr *eth_hdr(const struct sk_buff *skb)
{
    return (struct ethhdr *)skb_mac_header(skb);
}
static inline bool is_valid_ether_addr(const u8 *addr)
{
    return !(addr[0] & 1) && (addr[0] | addr[1] | addr[2] | addr[3] | addr[4] | addr[5]);
}
static inline void eth_hw_addr_set(struct net_device *dev, const u8 *addr)
{
    __builtin_memcpy(dev->dev_addr, addr, ETH_ALEN);
}
struct net_device *alloc_etherdev(int sizeof_priv);
__be16 eth_type_trans(struct sk_buff *skb, struct net_device *dev);
#endif
