/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_NETDEVICE_H
#define RELIEFNT_LINUX_NETDEVICE_H
#include <linux/device.h>
#include <linux/if.h>
#include <linux/ethtool.h>
#include <linux/skbuff.h>

#define NET_RX_SUCCESS 0
#define NET_RX_DROP 1
#define NET_IP_ALIGN 2
#define NET_SKB_PAD 64
#define NAPI_POLL_WEIGHT 64
#define SET_NETDEV_DEV(ndev, parent_dev) ((ndev)->dev.parent = (parent_dev))

typedef enum { NETDEV_TX_OK = 0x00, NETDEV_TX_BUSY = 0x10 } netdev_tx_t;
struct net_device_ops {
    int (*ndo_init)(struct net_device *dev);
    void (*ndo_uninit)(struct net_device *dev);
    int (*ndo_open)(struct net_device *dev);
    int (*ndo_stop)(struct net_device *dev);
    netdev_tx_t (*ndo_start_xmit)(struct sk_buff *skb, struct net_device *dev);
};
struct net_device_stats {
    unsigned long rx_packets, tx_packets, rx_bytes, tx_bytes;
    unsigned long rx_errors, tx_errors, rx_dropped, tx_dropped;
};
struct napi_struct {
    struct net_device *dev;
    struct sk_buff *skb;
    int (*poll)(struct napi_struct *, int);
    int weight;
    bool enabled, scheduled;
    int poll_error;
};
struct net_device {
    char name[IFNAMSIZ];
    int ifindex;
    unsigned int mtu, min_mtu, max_mtu;
    unsigned short hard_header_len;
    unsigned char addr_len, dev_addr[6], broadcast[6];
    const struct net_device_ops *netdev_ops;
    const struct ethtool_ops *ethtool_ops;
    struct net_device_stats stats;
    struct device dev;
    struct napi_struct *napi;
    bool carrier, running, tx_stopped, polling;
    spinlock_t rx_lock, tx_lock;
    /* Synchronous copy drivers can report a consumed packet's failure to
     * the native caller while retaining Linux ndo_start_xmit ownership. */
    int tx_error;
    struct sk_buff *rx_head, *rx_tail;
    unsigned int rx_count;
    unsigned char priv[] __attribute__((aligned(16)));
};
static inline void *netdev_priv(const struct net_device *dev) { return (void *)dev->priv; }
static inline bool netif_running(const struct net_device *dev) { return __atomic_load_n(&dev->running, __ATOMIC_ACQUIRE); }
static inline bool netif_carrier_ok(const struct net_device *dev) { return __atomic_load_n(&dev->carrier, __ATOMIC_RELAXED); }
static inline void netif_carrier_on(struct net_device *dev) { __atomic_store_n(&dev->carrier, true, __ATOMIC_RELAXED); }
static inline void netif_carrier_off(struct net_device *dev) { __atomic_store_n(&dev->carrier, false, __ATOMIC_RELAXED); }
static inline void netif_stop_queue(struct net_device *dev) { __atomic_store_n(&dev->tx_stopped, true, __ATOMIC_RELEASE); }
static inline void netif_start_queue(struct net_device *dev) { __atomic_store_n(&dev->tx_stopped, false, __ATOMIC_RELEASE); }
static inline void netif_wake_queue(struct net_device *dev) { netif_start_queue(dev); }
static inline bool netif_queue_stopped(const struct net_device *dev) { return __atomic_load_n(&dev->tx_stopped, __ATOMIC_ACQUIRE); }
int register_netdev(struct net_device *dev);
void unregister_netdev(struct net_device *dev);
void free_netdev(struct net_device *dev);
int netif_rx(struct sk_buff *skb);
int netif_receive_skb(struct sk_buff *skb);
struct sk_buff *__netdev_alloc_skb(struct net_device *dev, unsigned int len, gfp_t flags);
static inline struct sk_buff *netdev_alloc_skb(struct net_device *dev, unsigned int len)
{
    return __netdev_alloc_skb(dev, len, GFP_ATOMIC);
}
static inline struct sk_buff *netdev_alloc_skb_ip_align(struct net_device *dev, unsigned int len)
{
    if (len > UINT32_MAX - NET_IP_ALIGN)
        return NULL;
    struct sk_buff *skb = netdev_alloc_skb(dev, len + NET_IP_ALIGN);
    if (skb)
        skb_reserve(skb, NET_IP_ALIGN);
    return skb;
}
static inline struct sk_buff *napi_alloc_skb(struct napi_struct *napi, unsigned int len)
{
    return netdev_alloc_skb_ip_align(napi->dev, len);
}
void netif_napi_add_weight(struct net_device *dev, struct napi_struct *napi,
                           int (*poll)(struct napi_struct *, int), int weight);
static inline void netif_napi_add(struct net_device *dev, struct napi_struct *napi,
                                   int (*poll)(struct napi_struct *, int))
{
    netif_napi_add_weight(dev, napi, poll, NAPI_POLL_WEIGHT);
}
void netif_napi_del(struct napi_struct *napi);
void napi_enable(struct napi_struct *napi);
void napi_disable(struct napi_struct *napi);
void napi_schedule(struct napi_struct *napi);
bool napi_complete_done(struct napi_struct *napi, int work_done);
#endif
