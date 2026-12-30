/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_ETHTOOL_H
#define RELIEFNT_LINUX_ETHTOOL_H

#include <linux/types.h>
#include <uapi/linux/ethtool.h>
struct net_device;
struct ethtool_ops {
    void (*get_drvinfo)(struct net_device *dev, struct ethtool_drvinfo *info);
    u32 (*get_link)(struct net_device *dev);
};
u32 ethtool_op_get_link(struct net_device *dev);
#endif
