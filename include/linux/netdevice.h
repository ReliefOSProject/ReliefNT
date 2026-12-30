/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_NETDEVICE_H
#define RELIEFNT_LINUX_NETDEVICE_H
#include <linux/device.h>
#include <linux/bitops.h>
#include <uapi/linux/netdevice.h>
#include <net/net_namespace.h>
#include <linux/ethtool.h>
#include <linux/skbuff.h>
#include <linux/rculist.h>

#define NETDEV_ALIGN 32
#define NET_RX_SUCCESS 0
#define NET_RX_DROP 1
#define NET_IP_ALIGN 2
#define NET_SKB_PAD 64
#define NAPI_POLL_WEIGHT 64
#define SET_NETDEV_DEV(ndev, parent_dev) ((ndev)->dev.parent = (parent_dev))

struct net;
struct netlink_ext_ack;
#define NET_XMIT_SUCCESS 0x00
#define NET_XMIT_DROP 0x01
#define NET_XMIT_CN 0x02
#define NET_XMIT_MASK 0x0f
#define NETDEV_TX_MASK 0xf0
#define net_xmit_eval(rc) ((rc) == NET_XMIT_CN ? 0 : (rc))
#define net_xmit_errno(rc) ((rc) == NET_XMIT_CN ? 0 : -ENOBUFS)
enum netdev_tx { __NETDEV_TX_MIN = -2147483647 - 1, NETDEV_TX_OK = 0x00, NETDEV_TX_BUSY = 0x10 };
typedef enum netdev_tx netdev_tx_t;
static inline bool dev_xmit_complete(int rc) { return rc < NET_XMIT_MASK; }

enum netdev_state_t {
    __LINK_STATE_START, __LINK_STATE_PRESENT, __LINK_STATE_NOCARRIER,
    __LINK_STATE_LINKWATCH_PENDING, __LINK_STATE_DORMANT, __LINK_STATE_TESTING,
};

enum netdev_queue_state_t {
    __QUEUE_STATE_DRV_XOFF, __QUEUE_STATE_STACK_XOFF, __QUEUE_STATE_FROZEN,
};
#define QUEUE_STATE_DRV_XOFF BIT(__QUEUE_STATE_DRV_XOFF)
#define QUEUE_STATE_STACK_XOFF BIT(__QUEUE_STATE_STACK_XOFF)
#define QUEUE_STATE_FROZEN BIT(__QUEUE_STATE_FROZEN)
#define QUEUE_STATE_ANY_XOFF (QUEUE_STATE_DRV_XOFF | QUEUE_STATE_STACK_XOFF)
#define QUEUE_STATE_ANY_XOFF_OR_FROZEN (QUEUE_STATE_ANY_XOFF | QUEUE_STATE_FROZEN)
struct netdev_queue {
    struct net_device *dev;
    spinlock_t _xmit_lock;
    unsigned long trans_start;
    unsigned long state;
};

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
    struct list_head poll_list;
    unsigned long state;
    int weight;
    int (*poll)(struct napi_struct *, int);
    int list_owner;
    struct net_device *dev;
    struct sk_buff *skb;
    struct list_head dev_list;
    unsigned int napi_id;
    int irq;
};
enum {
    NAPI_STATE_SCHED,
    NAPI_STATE_MISSED,
    NAPI_STATE_DISABLE,
    NAPI_STATE_NPSVC,
    NAPI_STATE_LISTED,
    NAPI_STATE_NO_BUSY_POLL,
    NAPI_STATE_IN_BUSY_POLL,
    NAPI_STATE_PREFER_BUSY_POLL,
    NAPI_STATE_THREADED,
    NAPI_STATE_SCHED_THREADED,
};
enum {
    NAPIF_STATE_SCHED = BIT(NAPI_STATE_SCHED),
    NAPIF_STATE_MISSED = BIT(NAPI_STATE_MISSED),
    NAPIF_STATE_DISABLE = BIT(NAPI_STATE_DISABLE),
    NAPIF_STATE_NPSVC = BIT(NAPI_STATE_NPSVC),
    NAPIF_STATE_LISTED = BIT(NAPI_STATE_LISTED),
    NAPIF_STATE_NO_BUSY_POLL = BIT(NAPI_STATE_NO_BUSY_POLL),
    NAPIF_STATE_IN_BUSY_POLL = BIT(NAPI_STATE_IN_BUSY_POLL),
    NAPIF_STATE_PREFER_BUSY_POLL = BIT(NAPI_STATE_PREFER_BUSY_POLL),
    NAPIF_STATE_THREADED = BIT(NAPI_STATE_THREADED),
    NAPIF_STATE_SCHED_THREADED = BIT(NAPI_STATE_SCHED_THREADED),
};

enum netdev_reg_state {
    NETREG_UNINITIALIZED, NETREG_REGISTERED, NETREG_UNREGISTERING,
    NETREG_UNREGISTERED, NETREG_RELEASED, NETREG_DUMMY,
};

struct net_device {
    char name[IFNAMSIZ];
    unsigned long state;
    struct list_head dev_list, napi_list, unreg_list;
    possible_net_t nd_net;
    unsigned int flags, group, tx_queue_len;
    unsigned int num_tx_queues, num_rx_queues, real_num_tx_queues, real_num_rx_queues;
    unsigned short needed_headroom, needed_tailroom, type;
    u8 name_assign_type, addr_assign_type, reg_state;
    bool needs_free_netdev;
    void (*priv_destructor)(struct net_device *dev);
    int ifindex, irq;
    unsigned int mtu, min_mtu, max_mtu;
    unsigned short hard_header_len;
    unsigned char addr_len, dev_addr[6], broadcast[6];
    const struct net_device_ops *netdev_ops;
    const struct ethtool_ops *ethtool_ops;
    struct wireless_dev *ieee80211_ptr;
    struct net_device_stats stats;
    struct device dev;
    struct netdev_queue *_tx;
};

static inline void *netdev_priv(const struct net_device *dev)
{
    return (char *)dev + ((sizeof(*dev) + NETDEV_ALIGN - 1) & ~(size_t)(NETDEV_ALIGN - 1));
}
static inline bool netif_running(const struct net_device *dev) { return test_bit(__LINK_STATE_START, &dev->state); }
static inline bool netif_device_present(const struct net_device *dev) { return test_bit(__LINK_STATE_PRESENT, &dev->state); }
static inline bool netif_carrier_ok(const struct net_device *dev) { return !test_bit(__LINK_STATE_NOCARRIER, &dev->state); }
static inline void netif_carrier_on(struct net_device *dev) { clear_bit(__LINK_STATE_NOCARRIER, &dev->state); }
static inline void netif_carrier_off(struct net_device *dev) { set_bit(__LINK_STATE_NOCARRIER, &dev->state); }
static inline void netif_dormant_on(struct net_device *dev) { set_bit(__LINK_STATE_DORMANT, &dev->state); }
static inline void netif_dormant_off(struct net_device *dev) { clear_bit(__LINK_STATE_DORMANT, &dev->state); }
static inline bool netif_dormant(const struct net_device *dev) { return test_bit(__LINK_STATE_DORMANT, &dev->state); }
static inline struct netdev_queue *netdev_get_tx_queue(const struct net_device *dev, unsigned int index)
{
    return &dev->_tx[index];
}
static inline void netif_tx_stop_queue(struct netdev_queue *txq) { set_bit(__QUEUE_STATE_DRV_XOFF, &txq->state); }
static inline void netif_tx_start_queue(struct netdev_queue *txq) { clear_bit(__QUEUE_STATE_DRV_XOFF, &txq->state); }
static inline void netif_tx_wake_queue(struct netdev_queue *txq) { netif_tx_start_queue(txq); }
static inline bool netif_tx_queue_stopped(const struct netdev_queue *txq) { return test_bit(__QUEUE_STATE_DRV_XOFF, &txq->state); }
static inline void netif_stop_queue(struct net_device *dev) { netif_tx_stop_queue(netdev_get_tx_queue(dev, 0)); }
static inline void netif_start_queue(struct net_device *dev) { netif_tx_start_queue(netdev_get_tx_queue(dev, 0)); }
static inline void netif_wake_queue(struct net_device *dev) { netif_tx_wake_queue(netdev_get_tx_queue(dev, 0)); }
static inline bool netif_queue_stopped(const struct net_device *dev) { return netif_tx_queue_stopped(netdev_get_tx_queue(dev, 0)); }
static inline void netif_tx_stop_all_queues(struct net_device *dev)
{
    for (unsigned int i = 0; i < dev->num_tx_queues; ++i)
        netif_tx_stop_queue(netdev_get_tx_queue(dev, i));
}
static inline void netif_tx_start_all_queues(struct net_device *dev)
{
    for (unsigned int i = 0; i < dev->num_tx_queues; ++i)
        netif_tx_start_queue(netdev_get_tx_queue(dev, i));
}
static inline void netif_tx_wake_all_queues(struct net_device *dev)
{
    for (unsigned int i = 0; i < dev->num_tx_queues; ++i)
        netif_tx_wake_queue(netdev_get_tx_queue(dev, i));
}
#define netdev_for_each_napi(napi, dev) list_for_each_entry(napi, &(dev)->napi_list, dev_list)
#define for_each_netdev(net, dev) list_for_each_entry(dev, &(net)->dev_base_head, dev_list)
#define for_each_netdev_safe(net, dev, tmp) list_for_each_entry_safe(dev, tmp, &(net)->dev_base_head, dev_list)
#define for_each_netdev_rcu(net, dev) list_for_each_entry_rcu(dev, &(net)->dev_base_head, dev_list)
static inline struct net *dev_net(const struct net_device *dev) { return read_pnet(&dev->nd_net); }
static inline void dev_net_set(struct net_device *dev, struct net *net) { write_pnet(&dev->nd_net, net); }

struct net_device *alloc_netdev_mqs(int sizeof_priv, const char *name,
                                    unsigned char name_assign_type,
                                    void (*setup)(struct net_device *),
                                    unsigned int txqs, unsigned int rxqs);
#define alloc_netdev(size, name, type, setup) alloc_netdev_mqs(size, name, type, setup, 1, 1)
#define alloc_netdev_mq(size, name, type, setup, count) \
    alloc_netdev_mqs(size, name, type, setup, count, count)
int dev_new_index(struct net *net);
int dev_alloc_name(struct net_device *dev, const char *name);
int dev_change_name(struct net_device *dev, const char *name);
bool dev_valid_name(const char *name);
struct net_device *__dev_get_by_index(struct net *net, int ifindex);
struct net_device *__dev_get_by_name(struct net *net, const char *name);
struct net_device *dev_get_by_index_rcu(struct net *net, int ifindex);
struct net_device *dev_get_by_name_rcu(struct net *net, const char *name);
struct net_device *dev_get_by_index(struct net *net, int ifindex);
struct net_device *dev_get_by_name(struct net *net, const char *name);
void dev_hold(struct net_device *dev);
void synchronize_net(void);
void dev_put(struct net_device *dev);
int dev_open(struct net_device *dev, struct netlink_ext_ack *extack);
void dev_close(struct net_device *dev);
int register_netdevice(struct net_device *dev);
void unregister_netdevice(struct net_device *dev);
void unregister_netdevice_queue(struct net_device *dev, struct list_head *head);
void unregister_netdevice_many(struct list_head *head);
int register_netdev(struct net_device *dev);
void unregister_netdev(struct net_device *dev);
void free_netdev(struct net_device *dev);
int __dev_queue_xmit(struct sk_buff *skb, struct net_device *sb_dev);
static inline int dev_queue_xmit(struct sk_buff *skb)
{
    return __dev_queue_xmit(skb, NULL);
}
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
static inline bool napi_disable_pending(struct napi_struct *n)
{
    return test_bit(NAPI_STATE_DISABLE, &n->state);
}
static inline bool napi_is_scheduled(struct napi_struct *n)
{
    return test_bit(NAPI_STATE_SCHED, &n->state);
}
bool napi_schedule_prep(struct napi_struct *n);
void __napi_schedule(struct napi_struct *n);
void __napi_schedule_irqoff(struct napi_struct *n);
static inline bool napi_schedule(struct napi_struct *n)
{
    if (!napi_schedule_prep(n)) return false;
    __napi_schedule(n);
    return true;
}
static inline void napi_schedule_irqoff(struct napi_struct *n)
{
    if (napi_schedule_prep(n)) __napi_schedule_irqoff(n);
}
bool napi_complete_done(struct napi_struct *napi, int work_done);
static inline bool napi_complete(struct napi_struct *n)
{
    return napi_complete_done(n, 0);
}
static inline bool napi_reschedule(struct napi_struct *n)
{
    return napi_schedule(n);
}
#endif
