/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_DEVICE_H
#define RELIEFNT_NET_DEVICE_H

#include <reliefnt/types.h>

struct net_device;
struct net_proc_counters;
struct ethtool_drvinfo;

/* Immutable snapshot for routes and disconnected interfaces. */
struct netdev_identity {
    uint32_t present;
    uint32_t active;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t reserved;
    uint8_t mac[6];
};

int netdev_link_ready(struct net_device *dev);
void netdev_describe(struct net_device *dev, struct netdev_identity *out);
int netdev_driver_info(struct net_device *dev, struct ethtool_drvinfo *out);
int netdev_transmit_frame(struct net_device *dev, const void *bytes, uint32_t length);
int netdev_receive_frame(struct net_device *dev, void *frame, uint32_t capacity, uint32_t *out);

/** @brief Return the smallest live NIC index greater than after.
 * @param after Previous index, or zero. @return The next index or zero.
 */
uint32_t netdev_next(uint32_t after);
/** @brief Queue a coalesced task-context receive pass for one NIC.
 * @param ifindex Never-reused registered identity; stale IDs are ignored.
 * IRQ/task safe, no allocation or provider callback; hints received before
 * publication are retained, and no module/context pointer is queued.
 */
void netdev_rx_notify(uint32_t ifindex);
/** @brief Check whether a live NIC still relies on synchronous receive polling.
 * @param ifindex Stable NIC identity.
 * @return True for a published NIC that has never registered a receive hint.
 * IRQ-driven providers notify once after arming their interrupt source.
 */
bool netdev_rx_is_polling(uint32_t ifindex);
/** @brief Claim a pending visible NIC using circular index order.
 * @param after Previous serviced identity. @return Pending ID or zero.
 * Task context under network execution; consumers revalidate with netdev_poll.
 */
uint32_t netdev_rx_take(uint32_t after);
/** @brief Query one live provider under its owner pin.
 * @param ifindex Stable network index. @param out Initialized driver information.
 * @return Zero, -ENODEV or -EOPNOTSUPP. Task context, no reference escapes.
 */
int netdev_get_drvinfo(uint32_t ifindex,struct ethtool_drvinfo *out);
/** @brief Query carrier readiness of the exact NIC.
 * @param ifindex Stable NIC index. @return Nonzero only when ready.
 */
int netdev_is_ready(uint32_t ifindex);
/** @brief Return the NIC MAC in core-owned storage.
 * @param ifindex Stable NIC index. @return Six bytes, or a zero address when
 * absent. Network execution ownership keeps the returned bytes stable.
 */
const uint8_t *netdev_mac(uint32_t ifindex);
/** @brief Send one Ethernet frame through the exact NIC.
 * @param ifindex Stable NIC index. @param frame Borrowed bytes.
 * @param length Number of bytes. @return Zero or negative Linux errno.
 */
int netdev_send(uint32_t ifindex, const void *frame, uint32_t length);
/** @brief Receive one frame from the exact NIC.
 * @param ifindex Stable NIC index. @param frame Writable buffer.
 * @param capacity Buffer bytes. @param out_length Optional returned size.
 * @return One frame, zero if empty, or negative Linux errno.
 */
int netdev_poll(uint32_t ifindex, void *frame, uint32_t capacity, uint32_t *out_length);
/** @brief Poll an IRQ-notified NIC without rejecting a carrier-change event.
 * @param ifindex Stable identity. @param frame Writable buffer.
 * @param capacity Buffer bytes. @param out_length Optional output size.
 * @return One, zero or negative errno. Task context under network execution;
 * keeps the normal provider-owner pin even when its cached carrier is down.
 */
int netdev_poll_notified(uint32_t ifindex, void *frame, uint32_t capacity, uint32_t *out_length);
/** @brief Copy an exact NIC identity, clearing the output if absent.
 * @param ifindex Stable NIC index. @param out Caller-owned nullable output.
 */
void netdev_get_info(uint32_t ifindex, struct netdev_identity *out);
/** @brief Copy counters observed for the exact NIC, or zeros if absent.
 * @param ifindex Stable NIC index. @param out Caller-owned nullable output.
 */
void netdev_counters(uint32_t ifindex, struct net_proc_counters *out);

/** @brief Notify the network stack after a NIC becomes visible.
 * @param ifindex Newly published stable index. Caller owns network execution.
 */
int net_device_attached(uint32_t ifindex);
/** @brief Notify the network stack after a NIC has been removed.
 * @param ifindex Removed stable index. Caller owns network execution.
 */
void net_device_detached(uint32_t ifindex);

#endif
