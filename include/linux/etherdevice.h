/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_ETHERDEVICE_H
#define RELIEFNT_LINUX_ETHERDEVICE_H
#include <linux/netdevice.h>
#include <linux/if_ether.h>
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
static inline bool is_zero_ether_addr(const u8 *addr)
{
    return !(addr[0] | addr[1] | addr[2] | addr[3] | addr[4] | addr[5]);
}
static inline bool is_multicast_ether_addr(const u8 *addr) { return addr[0] & 1; }
static inline void ether_addr_copy(u8 *dst, const u8 *src) { __builtin_memcpy(dst, src, ETH_ALEN); }
static inline bool ether_addr_equal(const u8 *a, const u8 *b) { return !__builtin_memcmp(a, b, ETH_ALEN); }
static inline void eth_broadcast_addr(u8 *addr) { __builtin_memset(addr, 0xff, ETH_ALEN); }
static inline void eth_zero_addr(u8 *addr) { __builtin_memset(addr, 0, ETH_ALEN); }
void ether_setup(struct net_device *dev);
struct net_device *alloc_etherdev_mqs(int sizeof_priv, unsigned int txqs, unsigned int rxqs);
#define alloc_etherdev(size) alloc_etherdev_mqs(size, 1, 1)
#define alloc_etherdev_mq(size, count) alloc_etherdev_mqs(size, count, count)
__be16 eth_type_trans(struct sk_buff *skb, struct net_device *dev);
#endif
