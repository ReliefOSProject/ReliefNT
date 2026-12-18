/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_WLAN_H
#define RELIEFNT_NET_WLAN_H

#include <reliefnt/types.h>

#define NET_WLAN_SSID_MAX 32u
#define NET_WLAN_BSS_MAX 16u
#define NET_WLAN_CHANNEL_MAX 64u

struct net_interface;
struct reliefnt_netdev_ops;

enum net_wlan_command {
    NET_WLAN_SCAN = 1,
    NET_WLAN_CONNECT,
    NET_WLAN_DISCONNECT,
};

enum net_wlan_result {
    NET_WLAN_SCAN_BSS = 1,
    NET_WLAN_SCAN_DONE,
    NET_WLAN_CONNECT_RESULT,
    NET_WLAN_LINK_LOST,
};

/** @brief A station scan filter or requested network. An empty BSSID is a wildcard. */
struct net_wlan_target {
    uint32_t frequency;
    uint8_t bssid[6], ssid_len, reserved;
    uint8_t ssid[NET_WLAN_SSID_MAX];
};

/** @brief One BSS discovered by a provider, with a binary SSID and mBm signal level. */
struct net_wlan_bss {
    struct net_wlan_target network;
    int32_t signal_mbm;
    uint16_t capability;
    uint16_t beacon_interval;
};

/** @brief Bounded FullMAC command copied by the provider before returning. */
struct net_wlan_request {
    uint64_t token;
    uint32_t command;
    uint16_t reason, reserved;
    struct net_wlan_target target;
};

/** @brief FullMAC completion. A spontaneous link loss carries its association token.
 * timed_out is one for an expired control deadline and zero for a peer's IEEE status.
 */
struct net_wlan_event {
    uint64_t token;
    uint32_t type;
    uint16_t status, reason;
    struct net_wlan_bss bss;
    uint32_t timed_out;
};

/** @brief Immutable provider channel capabilities, using Linux nl80211 band indices. */
struct net_wlan_capabilities {
    uint32_t count;
    struct {
        uint32_t frequency, band;
    } channels[NET_WLAN_CHANNEL_MAX];
};

/** @brief Asynchronous station operations; task context under network ownership.
 * submit returns zero on admission or negative errno. poll returns one event,
 * zero when empty, or negative errno. capabilities copies supported channels and
 * returns zero or negative errno. No callback waits for the radio.
 */
struct reliefnt_wlan_ops {
    int (*submit)(void *context, const struct net_wlan_request *request);
    int (*poll)(void *context, struct net_wlan_event *out);
    int (*capabilities)(void *context, struct net_wlan_capabilities *out);
};

/** @brief Readable station state owned by the associated network interface. */
struct net_wlan_station {
    struct net_wlan_capabilities capabilities;
    uint64_t deadline_ms, association, stop_retry_ms;
    struct net_wlan_request pending, stopping;
    struct net_wlan_bss connected;
    struct net_wlan_bss scan[NET_WLAN_BSS_MAX], staged[NET_WLAN_BSS_MAX];
    uint32_t scan_count, staged_count, generation;
};

#ifdef CONFIG_WLAN
/** @brief Register a Wi-Fi NIC and its station callbacks with the initializing owner.
 * @param ops Required Ethernet data callbacks. @param wlan Required station callbacks.
 * @param context Driver-owned device. @param out_ifindex Receives its stable index.
 * @return Zero or a negative errno. Publication and drain follow driver_register_netdev.
 */
int driver_register_wlan_netdev(const struct reliefnt_netdev_ops *ops,
                              const struct reliefnt_wlan_ops *wlan, void *context,
                              uint32_t *out_ifindex);

/** @brief Query whether a live device registered station operations.
 * @param ifindex Stable device identity. @return True for a live Wi-Fi device.
 */
bool netdev_wlan_present(uint32_t ifindex);

/** @brief Submit one station command while pinning its provider.
 * @param ifindex Stable device identity. @param request Borrowed command.
 * @return Provider result or -ENODEV.
 */
int netdev_wlan_submit(uint32_t ifindex, const struct net_wlan_request *request);

/** @brief Dequeue one station event while pinning its provider.
 * @param ifindex Stable device identity. @param out Writable event buffer.
 * @return Provider result or -ENODEV.
 */
int netdev_wlan_poll(uint32_t ifindex, struct net_wlan_event *out);

/** @brief Copy immutable channel capabilities while pinning the provider.
 * @param ifindex Stable device identity. @param out Writable capabilities.
 * @return Zero or a negative errno.
 */
int netdev_wlan_capabilities(uint32_t ifindex, struct net_wlan_capabilities *out);

/** @brief Allocate station state for a wireless interface before publication.
 * @param iface Interface being initialized. @return Zero or negative errno.
 */
int net_wlan_attach(struct net_interface *iface);

/** @brief Release station state after its provider has been drained.
 * @param iface Removed interface. A wired interface has no state to release.
 */
void net_wlan_detach(struct net_interface *iface);

/** @brief Cancel pending control and drop association on administrative down.
 * @param iface Interface with administrative state already down.
 */
void net_wlan_down(struct net_interface *iface);

/** @brief Start a user-authorized scan, association or disconnect.
 * @param iface Borrowed live station interface. @param request Command without token.
 * @return Zero on admission, or negative errno without changing pending state.
 */
int net_wlan_submit(struct net_interface *iface, const struct net_wlan_request *request);

/** @brief Report whether the protocol worker needs to service a station.
 * @return True while a live interface has wireless station state.
 */
bool net_wlan_present(void);

/** @brief Process bounded station completions and timeouts under network ownership. */
void net_wlan_service(void);

/** @brief Publish a validated station event to its Linux generic-netlink group.
 * @param iface Borrowed live station. @param event Completed command or link loss.
 * @param local True for a locally requested disassociation.
 */
void netlink_wlan_event(const struct net_interface *iface, const struct net_wlan_event *event,
                       bool local);
#endif

#endif
