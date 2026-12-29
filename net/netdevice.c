/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/etherdevice.h>
#include <linux/pci.h>
#include <reliefnt/net_device.h>

/* The native network service admits drivers under their module owner and
 * pins the provider for each callback. One poll instance per Ethernet port. */
#define RX_BACKLOG 64U

static void release_netdev(struct device *device)
{
    kfree(container_of(device, struct net_device, dev));
}

struct net_device *alloc_etherdev(int sizeof_priv)
{
    if (sizeof_priv < 0)
        return NULL;
    struct net_device *dev = kzalloc(sizeof(*dev) + (unsigned int)sizeof_priv, GFP_KERNEL);
    if (!dev)
        return NULL;
    dev->dev.init_name = dev->name;
    dev->dev.release = release_netdev;
    device_initialize(&dev->dev);
    __builtin_memcpy(dev->name, "eth%d", 6);
    dev->mtu = dev->max_mtu = ETH_DATA_LEN;
    dev->min_mtu = 68;
    dev->addr_len = ETH_ALEN;
    dev->hard_header_len = ETH_HLEN;
    __builtin_memset(dev->broadcast, 0xff, ETH_ALEN);
    netif_carrier_on(dev);
    return dev;
}
EXPORT_SYMBOL(alloc_etherdev);

void free_netdev(struct net_device *dev)
{
    if (dev && !dev->ifindex && !device_is_registered(&dev->dev))
        put_device(&dev->dev);
}
EXPORT_SYMBOL(free_netdev);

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
static int driver_info(void *context, struct ethtool_drvinfo *info)
{
    struct net_device *dev = context;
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

static int link_ready(void *context)
{
    struct net_device *dev = context;
    if (!netif_running(dev))
        return 0;
    if (dev->ethtool_ops && dev->ethtool_ops->get_link)
        return dev->ethtool_ops->get_link(dev) != 0;
    return netif_carrier_ok(dev);
}

static const uint8_t *station_address(void *context)
{
    return ((struct net_device *)context)->dev_addr;
}

static void describe_device(void *context, struct e1000_info *out)
{
    struct net_device *dev = context;
    if (!out)
        return;
    *out = (struct e1000_info){ .present = 1, .active = link_ready(dev) };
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

static int transmit_frame(void *context, const void *bytes, uint32_t length)
{
    struct net_device *dev = context;
    if (!bytes || length < ETH_HLEN)
        return -EINVAL;
    if (length > dev->mtu + ETH_HLEN) {
        const struct ethhdr *header = bytes;
        if (length > dev->mtu + ETH_HLEN + 4 ||
            (header->h_proto != __builtin_bswap16(0x8100) &&
             header->h_proto != __builtin_bswap16(0x88a8)))
            return -EMSGSIZE;
    }
    if (!link_ready(dev))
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
    unsigned long flags;
    spin_lock_irqsave(&dev->tx_lock, flags);
    dev->tx_error = 0;
    netdev_tx_t status = netif_queue_stopped(dev) ? NETDEV_TX_BUSY :
        dev->netdev_ops->ndo_start_xmit(skb, dev);
    int result = dev->tx_error;
    spin_unlock_irqrestore(&dev->tx_lock, flags);
    if (status == NETDEV_TX_OK)
        return result; /* The driver owns the packet, possibly already freed. */
    /* BUSY leaves ownership here. The native caller retries its own bytes. */
    kfree_skb(skb);
    return -EAGAIN;
}

static struct sk_buff *dequeue(struct net_device *dev)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->rx_lock, flags);
    struct sk_buff *skb = dev->rx_head;
    if (skb) {
        dev->rx_head = skb->next;
        if (!dev->rx_head)
            dev->rx_tail = NULL;
        skb->next = NULL;
        --dev->rx_count;
    }
    spin_unlock_irqrestore(&dev->rx_lock, flags);
    return skb;
}

int netif_rx(struct sk_buff *skb)
{
    struct net_device *dev = skb ? skb->dev : NULL;
    if (!dev || !netif_running(dev))
        goto drop;
    unsigned long flags;
    spin_lock_irqsave(&dev->rx_lock, flags);
    if (dev->rx_count == RX_BACKLOG || !netif_running(dev)) {
        ++dev->stats.rx_dropped;
        spin_unlock_irqrestore(&dev->rx_lock, flags);
        goto drop;
    }
    skb->next = NULL;
    if (!dev->rx_head)
        dev->rx_head = skb;
    else
        dev->rx_tail->next = skb;
    dev->rx_tail = skb;
    ++dev->rx_count;
    bool notify = !dev->polling;
    spin_unlock_irqrestore(&dev->rx_lock, flags);
    if (notify)
        netdev_rx_notify(dev->ifindex);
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

static int receive_frame(void *context, void *frame, uint32_t capacity, uint32_t *out)
{
    struct net_device *dev = context;
    if (out)
        *out = 0;
    if (!frame || !capacity)
        return -EINVAL;
    struct sk_buff *skb = dequeue(dev);
    struct napi_struct *napi = dev->napi;
    if (!skb && napi && __atomic_load_n(&napi->enabled, __ATOMIC_ACQUIRE)) {
        unsigned long flags;
        spin_lock_irqsave(&dev->rx_lock, flags);
        dev->polling = true;
        spin_unlock_irqrestore(&dev->rx_lock, flags);
        napi->poll_error = 0;
        /* One frame per native poll keeps interface round-robin fairness.
         * IRQ-less ports enter via the native polling fallback. */
        napi->poll(napi, 1);
        spin_lock_irqsave(&dev->rx_lock, flags);
        dev->polling = false;
        spin_unlock_irqrestore(&dev->rx_lock, flags);
        skb = dequeue(dev);
        if (!skb)
            return napi->poll_error;
    }
    if (!skb)
        return 0;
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

static const struct reliefnt_netdev_ops native_ops = {
    .version = RELIEFNT_NETDEV_OPS_VERSION, .struct_size = sizeof(native_ops),
    .is_ready = link_ready, .mac = station_address, .send = transmit_frame,
    .poll = receive_frame, .get_info = describe_device, .get_drvinfo = driver_info,
};

static void assign_name(struct net_device *dev)
{
    unsigned int number = dev->ifindex - 2, end = 3;
    do {
        dev->name[end++] = '0' + number % 10;
        number /= 10;
    } while (number);
    dev->name[end] = 0;
    for (unsigned int i = 3, j = end - 1; i < j; ++i, --j) {
        char digit = dev->name[i];
        dev->name[i] = dev->name[j];
        dev->name[j] = digit;
    }
}

static void purge_receive_queue(struct net_device *dev)
{
    struct sk_buff *skb;
    while ((skb = dequeue(dev))) kfree_skb(skb);
}

int register_netdev(struct net_device *dev)
{
    if (!dev || !dev->netdev_ops || !dev->netdev_ops->ndo_start_xmit ||
        !is_valid_ether_addr(dev->dev_addr))
        return -EINVAL;
    if (dev->ifindex)
        return -EBUSY;
    const struct net_device_ops *ops = dev->netdev_ops;
    int rc = ops->ndo_init ? ops->ndo_init(dev) : 0;
    if (rc)
        return rc;
    uint32_t index;
    rc = driver_register_netdev(&native_ops, dev, &index);
    if (rc)
        goto uninit;
    dev->ifindex = index;
    assign_name(dev);
    rc = device_add(&dev->dev);
    if (rc)
        goto unlink;
    __atomic_store_n(&dev->running, true, __ATOMIC_RELEASE);
    rc = ops->ndo_open ? ops->ndo_open(dev) : 0;
    if (!rc)
        return 0;
    __atomic_store_n(&dev->running, false, __ATOMIC_RELEASE);
    purge_receive_queue(dev);
    device_del(&dev->dev);
unlink:
    driver_unregister_netdev(index, dev);
    dev->ifindex = 0;
uninit:
    if (ops->ndo_uninit)
        ops->ndo_uninit(dev);
    return rc;
}
EXPORT_SYMBOL(register_netdev);

void unregister_netdev(struct net_device *dev)
{
    if (!dev || !dev->ifindex || driver_unregister_netdev(dev->ifindex, dev))
        return;
    __atomic_store_n(&dev->running, false, __ATOMIC_RELEASE);
    if (dev->netdev_ops->ndo_stop)
        dev->netdev_ops->ndo_stop(dev);
    purge_receive_queue(dev);
    device_del(&dev->dev);
    dev->ifindex = 0;
    if (dev->netdev_ops->ndo_uninit)
        dev->netdev_ops->ndo_uninit(dev);
}
EXPORT_SYMBOL(unregister_netdev);

void netif_napi_add_weight(struct net_device *dev, struct napi_struct *napi,
                           int (*poll)(struct napi_struct *, int), int weight)
{
    if (!dev || !napi || !poll || weight <= 0 || dev->napi)
        return;
    *napi = (struct napi_struct){.dev = dev, .poll = poll, .weight = weight};
    dev->napi = napi;
}
EXPORT_SYMBOL(netif_napi_add_weight);

void napi_enable(struct napi_struct *napi)
{
    __atomic_store_n(&napi->enabled, true, __ATOMIC_RELEASE);
}
EXPORT_SYMBOL(napi_enable);

void napi_disable(struct napi_struct *napi)
{
    /* Provider shutdown runs after the manager drains all poll callbacks. */
    __atomic_store_n(&napi->enabled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&napi->scheduled, false, __ATOMIC_RELEASE);
}
EXPORT_SYMBOL(napi_disable);

void netif_napi_del(struct napi_struct *napi)
{
    napi_disable(napi);
    kfree_skb(napi->skb);
    napi->skb = NULL;
    if (napi->dev && napi->dev->napi == napi)
        napi->dev->napi = NULL;
    napi->dev = NULL;
}
EXPORT_SYMBOL(netif_napi_del);

void napi_schedule(struct napi_struct *napi)
{
    if (__atomic_load_n(&napi->enabled, __ATOMIC_ACQUIRE) &&
        !__atomic_exchange_n(&napi->scheduled, true, __ATOMIC_ACQ_REL))
        netdev_rx_notify(napi->dev->ifindex);
}
EXPORT_SYMBOL(napi_schedule);

bool napi_complete_done(struct napi_struct *napi, int work_done)
{
    (void)work_done;
    __atomic_store_n(&napi->scheduled, false, __ATOMIC_RELEASE);
    return __atomic_load_n(&napi->enabled, __ATOMIC_ACQUIRE);
}
EXPORT_SYMBOL(napi_complete_done);
