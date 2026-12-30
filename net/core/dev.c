/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include <linux/etherdevice.h>
#include <linux/rtnetlink.h>
#include <linux/jiffies.h>
#include <linux/pci.h>
#include <reliefnt/net_device.h>
#ifdef CONFIG_CFG80211
#include "../wireless/core.h"
#endif

#include <linux/string.h>
#include <linux/rculist.h>
#include <reliefnt/deferred.h>
#include <reliefnt/text_stream.h>

#define RX_BACKLOG 64U

/* Keep allocation bookkeeping outside the driver-visible net_device.
 * The module reference taken on lookup outlives removal of the PCI binding. */
struct netdev_allocation {
    void *base;
    struct module *owner;
    struct sk_buff_head input_pkt_queue;
    struct list_head poll_list;
    bool rx_pending, polling;
};

static inline struct netdev_allocation *netdev_allocation(struct net_device *dev)
{
    return (struct netdev_allocation *)dev - 1;
}

static void release_netdev(struct device *device)
{
    struct net_device *dev = container_of(device, struct net_device, dev);
    skb_queue_purge(&netdev_allocation(dev)->input_pkt_queue);
    kfree(dev->_tx);
    kfree(netdev_allocation(dev)->base);
}

struct net_device *alloc_netdev_mqs(int size, const char *name, unsigned char name_assign_type,
                                    void (*setup)(struct net_device *), unsigned int txqs,
                                    unsigned int rxqs)
{
    if (size < 0 || !name || strnlen(name, IFNAMSIZ) >= IFNAMSIZ || !setup ||
        !txqs || !rxqs || txqs > UINT16_MAX || rxqs > UINT16_MAX) return NULL;
    size_t prefix = sizeof(struct netdev_allocation) + NETDEV_ALIGN - 1;
    size_t aligned = (sizeof(struct net_device) + NETDEV_ALIGN - 1) & ~(size_t)(NETDEV_ALIGN - 1);
    void *allocation = kzalloc(prefix + aligned + (size_t)size, GFP_KERNEL);
    if (!allocation) return NULL;
    struct net_device *dev = (void *)(((uintptr_t)allocation + prefix) & ~(uintptr_t)(NETDEV_ALIGN - 1));
    netdev_allocation(dev)->base = allocation;
    dev->dev.init_name = dev->name;
    dev->dev.release = release_netdev;
    device_initialize(&dev->dev);
    INIT_LIST_HEAD(&dev->dev_list);
    INIT_LIST_HEAD(&dev->napi_list);
    INIT_LIST_HEAD(&dev->unreg_list);
    skb_queue_head_init(&netdev_allocation(dev)->input_pkt_queue);
    INIT_LIST_HEAD(&netdev_allocation(dev)->poll_list);
    dev->_tx = kcalloc(txqs, sizeof(*dev->_tx), GFP_KERNEL);
    if (!dev->_tx) {
        put_device(&dev->dev);
        return NULL;
    }
    for (unsigned int i = 0; i < txqs; ++i) {
        dev->_tx[i].dev = dev;
        spin_lock_init(&dev->_tx[i]._xmit_lock);
    }
    dev_net_set(dev, &init_net);
    dev->group = INIT_NETDEV_GROUP;
    dev->tx_queue_len = 1000;
    dev->num_tx_queues = dev->real_num_tx_queues = txqs;
    dev->num_rx_queues = dev->real_num_rx_queues = rxqs;
    netif_carrier_on(dev);
    setup(dev);
    strscpy(dev->name, name);
    dev->name_assign_type = name_assign_type;
    return dev;
}
EXPORT_SYMBOL(alloc_netdev_mqs);

void free_netdev(struct net_device *dev)
{
    if (!dev || (dev->reg_state != NETREG_UNINITIALIZED &&
                 dev->reg_state != NETREG_UNREGISTERED)) return;
    struct napi_struct *napi, *next;
    list_for_each_entry_safe(napi, next, &dev->napi_list, dev_list)
        netif_napi_del(napi);
    dev->reg_state = NETREG_RELEASED;
    put_device(&dev->dev);
}
EXPORT_SYMBOL(free_netdev);

void synchronize_net(void)
{
    synchronize_rcu();
}
EXPORT_SYMBOL(synchronize_net);

struct net_device *dev_get_by_index_rcu(struct net *net, int ifindex)
{
    if (!net) net = &init_net;
    struct net_device *dev;
    for_each_netdev_rcu(net, dev)
        if (dev->ifindex == ifindex) return dev;
    return NULL;
}
EXPORT_SYMBOL(dev_get_by_index_rcu);

struct net_device *dev_get_by_name_rcu(struct net *net, const char *name)
{
    if (!net) net = &init_net;
    struct net_device *dev;
    for_each_netdev_rcu(net, dev)
        if (!strncmp(dev->name, name, IFNAMSIZ)) return dev;
    return NULL;
}
EXPORT_SYMBOL(dev_get_by_name_rcu);

struct net_device *__dev_get_by_index(struct net *net, int ifindex)
{
    return dev_get_by_index_rcu(net, ifindex);
}
EXPORT_SYMBOL(__dev_get_by_index);

struct net_device *__dev_get_by_name(struct net *net, const char *name)
{
    return dev_get_by_name_rcu(net, name);
}
EXPORT_SYMBOL(__dev_get_by_name);

static struct net_device *netdev_try_get(struct net_device *dev)
{
    if (!dev) return NULL;
    struct module *owner = netdev_allocation(dev)->owner;
    if (!try_module_get(owner)) return NULL;
    if (get_device(&dev->dev)) return dev;
    module_put(owner);
    return NULL;
}

struct net_device *dev_get_by_index(struct net *net, int ifindex)
{
    rcu_read_lock();
    struct net_device *dev = netdev_try_get(dev_get_by_index_rcu(net, ifindex));
    rcu_read_unlock();
    return dev;
}
EXPORT_SYMBOL(dev_get_by_index);

struct net_device *dev_get_by_name(struct net *net, const char *name)
{
    rcu_read_lock();
    struct net_device *dev = netdev_try_get(dev_get_by_name_rcu(net, name));
    rcu_read_unlock();
    return dev;
}
EXPORT_SYMBOL(dev_get_by_name);

void dev_hold(struct net_device *dev)
{
    if (dev && get_device(&dev->dev)) __module_get(netdev_allocation(dev)->owner);
}
EXPORT_SYMBOL(dev_hold);

void dev_put(struct net_device *dev)
{
    if (!dev) return;
    struct module *owner = netdev_allocation(dev)->owner;
    put_device(&dev->dev);
    module_put(owner);
}
EXPORT_SYMBOL(dev_put);

/** @brief Default ethtool link callback for devices reporting carrier changes. */
u32 ethtool_op_get_link(struct net_device *dev)
{
    return netif_carrier_ok(dev);
}
EXPORT_SYMBOL(ethtool_op_get_link);

/** @brief Fill an absent ethtool identity string from its bound PCI parent. */
static void copy_identity(char out[32], const char *text)
{
    if (!text || out[0]) return;
    unsigned i = 0;
    while (i < 31 && text[i]) { out[i] = text[i]; ++i; }
    out[i] = 0;
}

/** @brief Run the optional driver query while the network service pins the NIC. */
int netdev_driver_info(struct net_device *dev, struct ethtool_drvinfo *info)
{
    struct device *parent = dev->dev.parent;
    if (dev->ethtool_ops && dev->ethtool_ops->get_drvinfo)
        dev->ethtool_ops->get_drvinfo(dev, info);
    else if (!parent || !parent->driver)
        return -EOPNOTSUPP;
    if (parent) {
        copy_identity(info->bus_info, dev_name(parent));
        if (parent->driver) copy_identity(info->driver, parent->driver->name);
    }
    return 0;
}

int netdev_link_ready(struct net_device *dev)
{
    if (!netif_running(dev))
        return 0;
    if (dev->ethtool_ops && dev->ethtool_ops->get_link)
        return dev->ethtool_ops->get_link(dev) != 0;
    return netif_carrier_ok(dev);
}

void netdev_describe(struct net_device *dev, struct netdev_identity *out)
{
    if (!out)
        return;
    *out = (struct netdev_identity){ .present = 1, .active = netdev_link_ready(dev) };
    __builtin_memcpy(out->mac, dev->dev_addr, ETH_ALEN);
    if (dev->dev.parent && dev->dev.parent->bus == &pci_bus_type) {
        const struct pci_dev *pdev = to_pci_dev(dev->dev.parent);
        out->vendor_id = pdev->vendor;
        out->device_id = pdev->device;
        out->bus = pdev->bus->number;
        out->slot = PCI_SLOT(pdev->devfn);
        out->function = PCI_FUNC(pdev->devfn);
    }
}

/** @brief Submit an skb through its selected device transmit queue.
 * @param skb Owned frame, consumed on all returns including congestion.
 * @param sb_dev Optional subordinate device used for traffic-class selection.
 * @return A NET_XMIT result or negative errno. No locks span skb destruction.
 */
int __dev_queue_xmit(struct sk_buff *skb, struct net_device *sb_dev)
{
    struct net_device *dev = skb->dev;
    if (!dev || !netif_running(dev) || !netif_device_present(dev)) {
        kfree_skb(skb);
        return -ENETDOWN;
    }
    skb_reset_mac_header(skb);
    unsigned int mapping = skb_get_queue_mapping(skb);
    if (mapping >= dev->real_num_tx_queues ||
        (sb_dev && mapping >= sb_dev->real_num_tx_queues))
        mapping = 0;
    skb_set_queue_mapping(skb, mapping);
    struct netdev_queue *txq = netdev_get_tx_queue(dev, mapping);
    unsigned long flags;
    spin_lock_irqsave(&txq->_xmit_lock, flags);
    netdev_tx_t rc = NETDEV_TX_BUSY;
    if (!(txq->state & QUEUE_STATE_ANY_XOFF_OR_FROZEN))
        rc = dev->netdev_ops->ndo_start_xmit(skb, dev);
    if (rc == NETDEV_TX_OK) txq->trans_start = jiffies;
    spin_unlock_irqrestore(&txq->_xmit_lock, flags);
    if (dev_xmit_complete(rc)) return rc;
    /* A busy driver retained no reference. Drop on the noqueue path. */
    ++dev->stats.tx_dropped;
    kfree_skb(skb);
    return -ENETDOWN;
}
EXPORT_SYMBOL(__dev_queue_xmit);

int netdev_transmit_frame(struct net_device *dev, const void *bytes, uint32_t length)
{
    if (!bytes || length < ETH_HLEN)
        return -EINVAL;
    if (length > dev->mtu + ETH_HLEN) {
        const struct ethhdr *header = bytes;
        if (length > dev->mtu + ETH_HLEN + 4 ||
            (header->h_proto != __builtin_bswap16(0x8100) &&
             header->h_proto != __builtin_bswap16(0x88a8)))
            return -EMSGSIZE;
    }
    if (!netdev_link_ready(dev))
        return -ENETDOWN;
    if (netif_queue_stopped(dev))
        return -EAGAIN;
    struct sk_buff *skb = netdev_alloc_skb_ip_align(dev, length);
    if (!skb)
        return -ENOMEM;
    skb_put_data(skb, bytes, length);
    skb_reset_mac_header(skb);
    skb->protocol = eth_hdr(skb)->h_proto;
    skb->network_header = skb->mac_header + ETH_HLEN;
    int rc = dev_queue_xmit(skb);
    return rc > 0 ? net_xmit_errno(rc) : rc;
}

int netif_rx(struct sk_buff *skb)
{
    struct net_device *dev = skb ? skb->dev : NULL;
    if (!dev || !netif_running(dev))
        goto drop;
    struct netdev_allocation *alloc = netdev_allocation(dev);
    struct sk_buff_head *queue = &alloc->input_pkt_queue;
    unsigned long flags;
    spin_lock_irqsave(&queue->lock, flags);
    if (skb_queue_len(queue) >= RX_BACKLOG || !netif_running(dev)) {
        ++dev->stats.rx_dropped;
        spin_unlock_irqrestore(&queue->lock, flags);
        goto drop;
    }
    __skb_queue_tail(queue, skb);
    bool notify = !alloc->polling;
    spin_unlock_irqrestore(&queue->lock, flags);
    if (notify) netdev_rx_notify(dev->ifindex);
    return NET_RX_SUCCESS;
drop:
    kfree_skb(skb);
    return NET_RX_DROP;
}
EXPORT_SYMBOL(netif_rx);

int netif_receive_skb(struct sk_buff *skb)
{
    return netif_rx(skb);
}
EXPORT_SYMBOL(netif_receive_skb);

/* The network worker serializes polling and close. IRQ producers touch
 * poll_list only under the queue lock and never run a poll method. */
static void napi_poll_device(struct net_device *dev)
{
    struct netdev_allocation *alloc = netdev_allocation(dev);
    struct sk_buff_head *queue = &alloc->input_pkt_queue;
    struct napi_struct *napi;
    unsigned long flags;
    spin_lock_irqsave(&queue->lock, flags);
    bool idle = list_empty(&alloc->poll_list);
    spin_unlock_irqrestore(&queue->lock, flags);
    if (!dev->irq && idle) {
        netdev_for_each_napi(napi, dev) {
            if (!napi_is_scheduled(napi) && napi_schedule_prep(napi)) {
                spin_lock_irqsave(&queue->lock, flags);
                list_add_tail(&napi->poll_list, &alloc->poll_list);
                spin_unlock_irqrestore(&queue->lock, flags);
            }
        }
    }
    spin_lock_irqsave(&queue->lock, flags);
    napi = list_first_entry_or_null(&alloc->poll_list, struct napi_struct, poll_list);
    if (!napi || alloc->polling) {
        spin_unlock_irqrestore(&queue->lock, flags);
        return;
    }
    list_del_init(&napi->poll_list);
    alloc->polling = true;
    spin_unlock_irqrestore(&queue->lock, flags);
    int budget = napi->weight < (int)RX_BACKLOG ? napi->weight : (int)RX_BACKLOG;
    int done = napi->poll(napi, budget);
    spin_lock_irqsave(&queue->lock, flags);
    alloc->polling = false;
    if (done >= budget && napi_is_scheduled(napi) && list_empty(&napi->poll_list))
        list_add_tail(&napi->poll_list, &alloc->poll_list);
    bool pending = !list_empty(&alloc->poll_list) || skb_queue_len(queue) > 1;
    spin_unlock_irqrestore(&queue->lock, flags);
    if (pending) netdev_rx_notify(dev->ifindex);
}

int netdev_receive_frame(struct net_device *dev, void *frame, uint32_t capacity, uint32_t *out)
{
    if (out) *out = 0;
    if (!frame || !capacity) return -EINVAL;
    struct sk_buff_head *queue = &netdev_allocation(dev)->input_pkt_queue;
    struct sk_buff *skb = skb_dequeue(queue);
    if (!skb) {
        napi_poll_device(dev);
        skb = skb_dequeue(queue);
    }
    if (!skb) return 0;
    unsigned int start = skb->mac_header == UINT16_MAX ? skb_headroom(skb) : skb->mac_header;
    int rc = -EBADMSG;
    if (start <= skb_headroom(skb) && skb->tail - start + skb->data_len >= ETH_HLEN) {
        unsigned int header = skb_headroom(skb) - start;
        unsigned int length = header + skb->len;
        rc = -EMSGSIZE;
        if (length <= capacity && length <= INT32_MAX &&
            !skb_copy_bits(skb, -(int)header, frame, length)) {
            if (out)
                *out = length;
            rc = 1;
        }
    }
    consume_skb(skb);
    return rc;
}

bool dev_valid_name(const char *name)
{
    if (!name || !*name || strnlen(name, IFNAMSIZ) == IFNAMSIZ ||
        !strcmp(name, ".") || !strcmp(name, "..")) return false;
    for (const char *s = name; *s; ++s)
        if (*s == '/' || *s == ':' || *s == ' ' || (*s >= '\t' && *s <= '\r')) return false;
    return true;
}
EXPORT_SYMBOL(dev_valid_name);

int dev_alloc_name(struct net_device *dev, const char *name)
{
    if (!dev_valid_name(name)) return -EINVAL;
    struct net *net = dev_net(dev);
    const char *slot = strchr(name, '%');
    if (slot && (slot[1] != 'd' || strchr(slot + 2, '%'))) return -EINVAL;
    char candidate[IFNAMSIZ] = {0};
    for (unsigned int i = 0; i < 32768; ++i) {
        if (slot) {
            struct text_stream text = { .buffer = candidate, .capacity = IFNAMSIZ - 1 };
            text_bytes(&text, name, slot - name);
            text_unsigned(&text, i);
            text_string(&text, slot + 2);
            if (text.position >= IFNAMSIZ) return -ENFILE;
            candidate[text.written] = 0;
        } else strscpy(candidate, name);
        if (!__dev_get_by_name(net, candidate) && !net_interface_index(net, candidate)) {
            strscpy(dev->name, candidate);
            return i;
        }
        if (!slot) return -EEXIST;
    }
    return -ENFILE;
}
EXPORT_SYMBOL(dev_alloc_name);

int dev_change_name(struct net_device *dev, const char *name)
{
    if (!dev_valid_name(name)) return -EINVAL;
    if (netif_running(dev)) return -EBUSY;
    struct net *net = dev_net(dev);
    return net_interface_rename(net == &init_net ? NULL : net, dev->ifindex, name);
}

int dev_new_index(struct net *net)
{
    if (!net) net = &init_net;
    do {
        net->ifindex = net->ifindex >= INT32_MAX ? 1 : net->ifindex + 1;
    } while (__dev_get_by_index(net, net->ifindex) || net_interface_get(net, net->ifindex));
    return net->ifindex;
}

static void purge_receive_queue(struct net_device *dev)
{
    skb_queue_purge(&netdev_allocation(dev)->input_pkt_queue);
}

int dev_open(struct net_device *dev, struct netlink_ext_ack *extack)
{
    (void)extack;
    if (!dev || !dev->ifindex || !device_is_registered(&dev->dev)) return -ENODEV;
    if (netif_running(dev)) return 0;
    set_bit(__LINK_STATE_START, &dev->state);
    int rc = dev->netdev_ops->ndo_open ? dev->netdev_ops->ndo_open(dev) : 0;
    if (rc) {
        clear_bit(__LINK_STATE_START, &dev->state);
        purge_receive_queue(dev);
        return rc;
    }
#ifdef CONFIG_CFG80211
    if (dev->ieee80211_ptr) dev->ieee80211_ptr->is_running = true;
#endif
    dev->flags |= IFF_UP;
    return 0;
}
EXPORT_SYMBOL(dev_open);

void dev_close(struct net_device *dev)
{
    if (!dev || !netif_running(dev)) return;
#ifdef CONFIG_CFG80211
    if (dev->ieee80211_ptr) {
        cfg80211_leave(dev->ieee80211_ptr);
        dev->ieee80211_ptr->is_running = false;
    }
#endif
    dev->flags &= ~IFF_UP;
    clear_bit(__LINK_STATE_START, &dev->state);
    if (dev->netdev_ops->ndo_stop) dev->netdev_ops->ndo_stop(dev);
    purge_receive_queue(dev);
}
EXPORT_SYMBOL(dev_close);

int register_netdevice(struct net_device *dev)
{
    if (!dev || !dev->netdev_ops || !dev->netdev_ops->ndo_start_xmit) return -EINVAL;
    if (dev->reg_state != NETREG_UNINITIALIZED) return -EBUSY;
    struct net *net = dev_net(dev);
    if (net != &init_net) return -EOPNOTSUPP;
    if (dev->ifindex < 0) return -EINVAL;
    if (dev->ifindex && (__dev_get_by_index(net, dev->ifindex) ||
                         net_interface_get(net, dev->ifindex))) return -EBUSY;
    int rc = dev_alloc_name(dev, dev->name);
    if (rc < 0) return rc;
    const struct net_device_ops *ops = dev->netdev_ops;
    rc = ops->ndo_init ? ops->ndo_init(dev) : 0;
    if (rc) return rc > 0 ? -EIO : rc;
    if (!dev->ifindex) dev->ifindex = dev_new_index(net);
    struct device *parent = dev->dev.parent;
    netdev_allocation(dev)->owner = parent && parent->driver ? parent->driver->owner : NULL;
    rc = device_add(&dev->dev);
    if (rc) goto uninit;
#ifdef CONFIG_CFG80211
    if (dev->ieee80211_ptr) {
        rc = cfg80211_register_wdev(dev->ieee80211_ptr, dev);
        if (rc) goto del_device;
    }
#endif
    set_bit(__LINK_STATE_PRESENT, &dev->state);
    dev->reg_state = NETREG_REGISTERED;
    list_add_tail_rcu(&dev->dev_list, &net->dev_base_head);
    rc = net_device_attached(dev->ifindex);
    if (!rc) {
        ++net->dev_base_seq;
        return 0;
    }
    dev->reg_state = NETREG_UNINITIALIZED;
    clear_bit(__LINK_STATE_PRESENT, &dev->state);
    list_del_rcu(&dev->dev_list);
    synchronize_net();
    INIT_LIST_HEAD(&dev->dev_list);
#ifdef CONFIG_CFG80211
    if (dev->ieee80211_ptr) cfg80211_unregister_wdev_locked(dev->ieee80211_ptr);
del_device:
#endif
    device_del(&dev->dev);
uninit:
    dev->ifindex = 0;
    if (ops->ndo_uninit) ops->ndo_uninit(dev);
    if (dev->priv_destructor) dev->priv_destructor(dev);
    return rc;
}
EXPORT_SYMBOL(register_netdevice);

int register_netdev(struct net_device *dev)
{
    unsigned long flags;
    kernel_execution_lock_irqsave(&flags);
    rtnl_lock();
    int rc = register_netdevice(dev);
    rtnl_unlock();
    kernel_execution_unlock_irqrestore(flags);
    return rc;
}
EXPORT_SYMBOL(register_netdev);

void unregister_netdevice(struct net_device *dev)
{
    if (!dev || dev->reg_state != NETREG_REGISTERED) return;
    dev_close(dev);
    dev->reg_state = NETREG_UNREGISTERING;
    clear_bit(__LINK_STATE_PRESENT, &dev->state);
    list_del_rcu(&dev->dev_list);
    ++dev_net(dev)->dev_base_seq;
    synchronize_net();
    net_device_detached(dev->ifindex);
#ifdef CONFIG_CFG80211
    if (dev->ieee80211_ptr) cfg80211_unregister_wdev_locked(dev->ieee80211_ptr);
#endif
    if (dev->netdev_ops->ndo_uninit) dev->netdev_ops->ndo_uninit(dev);
    device_del(&dev->dev);
    dev->reg_state = NETREG_UNREGISTERED;
    if (dev->priv_destructor) dev->priv_destructor(dev);
    if (dev->needs_free_netdev) free_netdev(dev);
}
EXPORT_SYMBOL(unregister_netdevice);

void unregister_netdev(struct net_device *dev)
{
    unsigned long flags;
    kernel_execution_lock_irqsave(&flags);
    rtnl_lock();
    unregister_netdevice(dev);
    rtnl_unlock();
    kernel_execution_unlock_irqrestore(flags);
}
EXPORT_SYMBOL(unregister_netdev);

void netif_napi_add_weight(struct net_device *dev, struct napi_struct *napi,
                           int (*poll)(struct napi_struct *, int), int weight)
{
    if (!dev || !napi || !poll || weight <= 0 || test_and_set_bit(NAPI_STATE_LISTED, &napi->state))
        return;
    INIT_LIST_HEAD(&napi->poll_list);
    napi->dev = dev;
    napi->poll = poll;
    napi->weight = weight;
    napi->list_owner = -1;
    napi->irq = -1;
    napi->state |= NAPIF_STATE_SCHED | NAPIF_STATE_NPSVC;
    list_add(&napi->dev_list, &dev->napi_list);
}
EXPORT_SYMBOL(netif_napi_add_weight);

void napi_enable(struct napi_struct *napi)
{
    __atomic_fetch_and(&napi->state,
                       ~(unsigned long)(NAPIF_STATE_SCHED | NAPIF_STATE_NPSVC | NAPIF_STATE_MISSED),
                       __ATOMIC_RELEASE);
}
EXPORT_SYMBOL(napi_enable);

void napi_disable(struct napi_struct *napi)
{
    if (!napi->dev) return;
    set_bit(NAPI_STATE_DISABLE, &napi->state);
    struct netdev_allocation *alloc = netdev_allocation(napi->dev);
    unsigned long flags;
    /* Poll and device close hold the same network execution ownership. */
    spin_lock_irqsave(&alloc->input_pkt_queue.lock, flags);
    list_del_init(&napi->poll_list);
    __atomic_fetch_or(&napi->state, NAPIF_STATE_SCHED | NAPIF_STATE_NPSVC, __ATOMIC_RELEASE);
    __atomic_fetch_and(&napi->state, ~(unsigned long)(NAPIF_STATE_DISABLE | NAPIF_STATE_MISSED),
                       __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&alloc->input_pkt_queue.lock, flags);
}
EXPORT_SYMBOL(napi_disable);

void netif_napi_del(struct napi_struct *napi)
{
    if (!napi || !test_and_clear_bit(NAPI_STATE_LISTED, &napi->state)) return;
    napi_disable(napi);
    list_del_init(&napi->dev_list);
    kfree_skb(napi->skb);
    napi->skb = NULL;
    napi->dev = NULL;
    synchronize_net();
}
EXPORT_SYMBOL(netif_napi_del);

bool napi_schedule_prep(struct napi_struct *n)
{
    unsigned long state = __atomic_load_n(&n->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (state & NAPIF_STATE_DISABLE) return false;
        unsigned long bit = state & NAPIF_STATE_SCHED ? NAPIF_STATE_MISSED : NAPIF_STATE_SCHED;
        if (__atomic_compare_exchange_n(&n->state, &state, state | bit, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return bit == NAPIF_STATE_SCHED;
    }
}
EXPORT_SYMBOL(napi_schedule_prep);

void __napi_schedule(struct napi_struct *n)
{
    struct net_device *dev = n->dev;
    struct netdev_allocation *alloc = netdev_allocation(dev);
    unsigned long flags;
    spin_lock_irqsave(&alloc->input_pkt_queue.lock, flags);
    bool add = list_empty(&n->poll_list) &&
               !(n->state & (NAPIF_STATE_DISABLE | NAPIF_STATE_NPSVC));
    if (add) list_add_tail(&n->poll_list, &alloc->poll_list);
    spin_unlock_irqrestore(&alloc->input_pkt_queue.lock, flags);
    if (add) netdev_rx_notify(dev->ifindex);
}
EXPORT_SYMBOL(__napi_schedule);

void __napi_schedule_irqoff(struct napi_struct *n)
{
    __napi_schedule(n);
}
EXPORT_SYMBOL(__napi_schedule_irqoff);

bool napi_complete_done(struct napi_struct *n, int work_done)
{
    (void)work_done;
    unsigned long state = __atomic_load_n(&n->state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (state & (NAPIF_STATE_NPSVC | NAPIF_STATE_IN_BUSY_POLL)) return false;
        unsigned long next = state & ~(unsigned long)(NAPIF_STATE_MISSED | NAPIF_STATE_SCHED |
                                                       NAPIF_STATE_SCHED_THREADED |
                                                       NAPIF_STATE_PREFER_BUSY_POLL);
        if (state & NAPIF_STATE_MISSED) next |= NAPIF_STATE_SCHED;
        if (__atomic_compare_exchange_n(&n->state, &state, next, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
    }
    if (!(state & NAPIF_STATE_MISSED)) return true;
    __napi_schedule(n);
    return false;
}
EXPORT_SYMBOL(napi_complete_done);

/* The in-kernel IPv4/IPv6 transport still passes contiguous frames. Keep that
 * conversion behind the network core. Drivers see only skb and NAPI callbacks. */
static struct net_proc_counters proc_nic;

uint32_t netdev_next(uint32_t after)
{
    u32 result = 0;
    struct net_device *dev;
    for_each_netdev(&init_net, dev)
        if ((u32)dev->ifindex > after && (!result || (u32)dev->ifindex < result))
            result = dev->ifindex;
    return result;
}

void netdev_rx_notify(uint32_t ifindex)
{
    rcu_read_lock();
    struct net_device *dev = dev_get_by_index_rcu(&init_net, ifindex);
    if (dev && netif_running(dev)) {
        __atomic_store_n(&netdev_allocation(dev)->rx_pending, true, __ATOMIC_RELEASE);
        kernel_deferred_schedule(DEFERRED_NET_RX);
    }
    rcu_read_unlock();
}

bool netdev_rx_is_polling(uint32_t ifindex)
{
    struct net_device *dev = __dev_get_by_index(&init_net, ifindex);
    return dev && !dev->irq && netif_running(dev);
}

uint32_t netdev_rx_take(uint32_t after)
{
    struct net_device *dev, *first = NULL, *next = NULL;
    for_each_netdev(&init_net, dev) {
        if (!__atomic_load_n(&netdev_allocation(dev)->rx_pending, __ATOMIC_ACQUIRE)) continue;
        if (!first || dev->ifindex < first->ifindex) first = dev;
        if ((u32)dev->ifindex > after && (!next || dev->ifindex < next->ifindex)) next = dev;
    }
    if (!next) next = first;
    if (!next) return 0;
    __atomic_exchange_n(&netdev_allocation(next)->rx_pending, false, __ATOMIC_ACQ_REL);
    return next->ifindex;
}

int netdev_is_ready(uint32_t ifindex)
{
    struct net_device *dev = dev_get_by_index(&init_net, ifindex);
    if (!dev) return 0;
    int ready = netdev_link_ready(dev);
    dev_put(dev);
    return ready;
}

const uint8_t *netdev_mac(uint32_t ifindex)
{
    static const u8 zero[ETH_ALEN];
    struct net_device *dev = __dev_get_by_index(&init_net, ifindex);
    return dev ? dev->dev_addr : zero;
}

int netdev_send(uint32_t ifindex, const void *frame, uint32_t length)
{
    struct net_device *dev = dev_get_by_index(&init_net, ifindex);
    if (!dev) return -ENODEV;
    int rc = netdev_transmit_frame(dev, frame, length);
    if (!rc) {
        proc_nic.tx_bytes += length;
        ++proc_nic.tx_packets;
    } else ++proc_nic.tx_errors;
    dev_put(dev);
    return rc;
}

static int netdev_receive(uint32_t ifindex, void *frame, uint32_t capacity,
                          uint32_t *out_length, bool notified)
{
    if (out_length) *out_length = 0;
    struct net_device *dev = dev_get_by_index(&init_net, ifindex);
    if (!dev) return -ENODEV;
    if (!netif_running(dev) || (!notified && !netdev_link_ready(dev))) {
        dev_put(dev);
        return -ENETDOWN;
    }
    u32 length = 0;
    int rc = netdev_receive_frame(dev, frame, capacity, &length);
    if (rc > 0) {
        proc_nic.rx_bytes += length;
        ++proc_nic.rx_packets;
    } else if (rc < 0) {
        ++proc_nic.rx_errors;
        if (rc == -EMSGSIZE || rc == -EBADMSG) ++proc_nic.rx_drops;
    }
    if (out_length) *out_length = length;
    dev_put(dev);
    return rc;
}

int netdev_poll(uint32_t ifindex, void *frame, uint32_t capacity, uint32_t *out_length)
{
    return netdev_receive(ifindex, frame, capacity, out_length, false);
}

int netdev_poll_notified(uint32_t ifindex, void *frame, uint32_t capacity, uint32_t *out_length)
{
    return netdev_receive(ifindex, frame, capacity, out_length, true);
}

void netdev_get_info(uint32_t ifindex, struct netdev_identity *out)
{
    if (!out) return;
    *out = (struct netdev_identity){0};
    struct net_device *dev = dev_get_by_index(&init_net, ifindex);
    if (!dev) return;
    netdev_describe(dev, out);
    dev_put(dev);
}

int netdev_get_drvinfo(uint32_t ifindex, struct ethtool_drvinfo *out)
{
    if (!out) return -EINVAL;
    struct net_device *dev = dev_get_by_index(&init_net, ifindex);
    if (!dev) return -ENODEV;
    int rc = netdev_driver_info(dev, out);
    dev_put(dev);
    return rc;
}

void netdev_counters(uint32_t ifindex, struct net_proc_counters *out)
{
    if (!out) return;
    *out = (struct net_proc_counters){0};
    struct net_device *dev = __dev_get_by_index(&init_net, ifindex);
    if (!dev) return;
    const struct net_device_stats *stats = &dev->stats;
    *out = (struct net_proc_counters) {
        .rx_bytes = stats->rx_bytes, .rx_packets = stats->rx_packets,
        .rx_errors = stats->rx_errors, .rx_drops = stats->rx_dropped,
        .tx_bytes = stats->tx_bytes, .tx_packets = stats->tx_packets,
        .tx_errors = stats->tx_errors,
    };
}

void net_device_counters(struct net_proc_counters *out)
{
    if (out) *out = proc_nic;
}

/** @brief Stage teardown under RTNL or unregister a single device immediately. */
void unregister_netdevice_queue(struct net_device *dev, struct list_head *head)
{
    if (!head) unregister_netdevice(dev);
    else if (dev->reg_state == NETREG_REGISTERED && list_empty(&dev->unreg_list))
        list_add_tail(&dev->unreg_list, head);
}
EXPORT_SYMBOL(unregister_netdevice_queue);

/** @brief Detach all devices queued by network namespace exit handlers. */
void unregister_netdevice_many(struct list_head *head)
{
    while (!list_empty(head)) {
        struct net_device *dev = list_first_entry(head, struct net_device, unreg_list);
        list_del_init(&dev->unreg_list);
        unregister_netdevice(dev);
    }
}
EXPORT_SYMBOL(unregister_netdevice_many);
