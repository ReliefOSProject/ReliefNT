/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/etherdevice.h>
#include <linux/export.h>

void ether_setup(struct net_device *dev)
{
    dev->type = 1; /* ARPHRD_ETHER */
    dev->addr_len = ETH_ALEN;
    dev->hard_header_len = ETH_HLEN;
    dev->mtu = dev->max_mtu = ETH_DATA_LEN;
    dev->min_mtu = ETH_MIN_MTU;
    dev->flags = IFF_BROADCAST | IFF_MULTICAST;
    eth_broadcast_addr(dev->broadcast);
}
EXPORT_SYMBOL(ether_setup);

struct net_device *alloc_etherdev_mqs(int size, unsigned int txqs, unsigned int rxqs)
{
    return alloc_netdev_mqs(size, "eth%d", NET_NAME_ENUM, ether_setup, txqs, rxqs);
}
EXPORT_SYMBOL(alloc_etherdev_mqs);
