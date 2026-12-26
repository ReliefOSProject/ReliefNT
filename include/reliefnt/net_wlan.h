/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_WLAN_H
#define RELIEFNT_NET_WLAN_H

#include <reliefnt/types.h>

#define NET_WLAN_SSID_MAX 32u
#define NET_WLAN_BSS_MAX 16u
#define NET_WLAN_CHANNEL_MAX 64u
#define NET_WLAN_BAND_MAX 6u
#define NET_WLAN_RATE_MAX 12u
#define NET_WLAN_IE_MAX 2304u
#define NET_WLAN_ASSOC_IE_MAX 512u
#define NET_WLAN_SECURITY_WPA2_PSK (1u << 0)
#define NET_WLAN_SECURITY_PMF (1u << 1)
#define NET_WLAN_SECURITY_SAE (1u << 2)
#define NET_WLAN_CONNECT_PRIVACY (1u << 0)
#define NET_WLAN_CONNECT_CONTROL_PORT_NO_ENCRYPT (1u << 1)
#define NET_WLAN_CONNECT_EXTERNAL_AUTH (1u << 2)

struct net_interface;
struct net_namespace;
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
    NET_WLAN_KEY_RESULT,
    NET_WLAN_EXTERNAL_AUTH_START,
    NET_WLAN_MGMT_RECEIVED,
};

enum net_wlan_auth_operation {
    NET_WLAN_AUTH_STATUS = 1,
    NET_WLAN_AUTH_TRANSMIT,
};

/** @brief One nonblocking userspace SAE operation bound to a pending CONNECT.
 * The provider copies frame bytes before returning and retains no pointer.
 * STATUS uses IEEE status, TRANSMIT uses a complete authentication MPDU.
 * Authentication mathematics and secrets remain owned by wpa_supplicant.
 */
struct net_wlan_auth_request {
    uint64_t token;
    uint32_t operation, frequency, length;
    const uint8_t *frame;
    uint16_t status;
    bool no_ack, has_pmkid;
    uint8_t pmkid[16];
};

enum net_wlan_key_operation {
    NET_WLAN_KEY_INSTALL = 1,
    NET_WLAN_KEY_REMOVE,
    NET_WLAN_KEY_DEFAULT,
    NET_WLAN_KEY_DEFAULT_MGMT,
};

/** @brief Copied asynchronous key operation bound to one association generation.
 * Key/sequence bytes use the Linux nl80211 representation. Providers clear
 * temporary key copies after completion. Removed-key identity and replay state
 * may remain until association teardown to prevent counter rollback on reinstall.
 */
struct net_wlan_key_request {
    uint64_t token, association;
    uint32_t operation, cipher;
    uint8_t index, pairwise, key_length, sequence_length;
    uint8_t mode, default_types;
    uint8_t peer[6], sequence[6], key[32];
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

/** @brief Complete bounded information elements copied atomically with an event.
 * SCAN_BSS uses length bytes of beacon/probe IEs and request_length zero.
 * CONNECT_RESULT uses length response IE bytes followed by request_length
 * association request IE bytes in the same bytes array. Their sum is bounded
 * by NET_WLAN_IE_MAX. MGMT_RECEIVED uses length bytes of a complete MPDU and
 * request_length zero. Other events and an empty queue clear both lengths.
 * An empty SCAN_BSS value requests the legacy provider's synthesized SSID element.
 * This private kernel representation is independent of the QEMU wire ABI.
 */
struct net_wlan_ies {
    uint32_t length, request_length;
    uint8_t bytes[NET_WLAN_IE_MAX];
};

/** @brief Copied Linux CONNECT security policy and association IEs.
 * Suite selectors use host-order nl80211 values. IE bytes retain their wire
 * order. This private representation contains no password or derived key.
 * Providers reject unsupported suites before sending authentication frames.
 */
struct net_wlan_connect_security {
    uint32_t wpa_versions, auth_type, pairwise_cipher, group_cipher, akm_suite, mfp, flags;
    uint16_t ie_length;
    uint8_t ies[NET_WLAN_ASSOC_IE_MAX];
};

/** @brief Bounded FullMAC command copied by the provider before returning. */
struct net_wlan_request {
    uint64_t token;
    uint32_t command;
    uint16_t reason, reserved;
    struct net_wlan_target target;
    struct net_wlan_connect_security security;
};

/** @brief FullMAC completion. A spontaneous link loss carries its association token.
 * timed_out is one for an expired control deadline and zero for a peer's IEEE status.
 */
struct net_wlan_event {
    uint64_t token;
    uint32_t type;
    uint16_t status, reason;
    struct net_wlan_bss bss;
    union {
        uint32_t timed_out;
        int32_t error; /* Negative Linux errno for NET_WLAN_KEY_RESULT only. */
    };
};

/** @brief Immutable provider radio capabilities, using Linux nl80211 band indices.
 * Bitrates use 100 kbit/s units, as in NL80211_BITRATE_ATTR_RATE. Zero entries
 * are omitted. Every advertised channel's band must have at least one rate.
 */
struct net_wlan_capabilities {
    uint32_t count;
    /* Zero preserves the five-second control deadline. Hardware discovery may
     * request 5000 through 30000 ms for CONNECT, including its internal scan. */
    uint32_t connect_timeout_ms;
    uint32_t security; /* Implemented NET_WLAN_SECURITY_* capability bits. */
    struct {
        uint32_t frequency, band;
    } channels[NET_WLAN_CHANNEL_MAX];
    uint16_t bitrates[NET_WLAN_BAND_MAX][NET_WLAN_RATE_MAX];
};

/** @brief Asynchronous station operations; task context under network ownership.
 * submit returns zero on admission or negative errno. poll returns one event,
 * zero when empty, or negative errno. capabilities copies supported channels,
 * per-band bitrates and security capabilities, returning zero or negative errno.
 * Optional poll_info atomically copies a BSS's
 * complete IEs with its event. Both output objects are required and writable.
 * It clears both IE lengths for an empty queue or an event without IEs. poll keeps
 * its original event-only behavior. Optional enable queues user-requested
 * recovery after an administrative down-to-up transition. No callback waits
 * for the radio. Recovery completes asynchronously with carrier still down.
 */
struct reliefnt_wlan_ops {
    int (*submit)(void *context, const struct net_wlan_request *request);
    int (*poll)(void *context, struct net_wlan_event *out);
    int (*capabilities)(void *context, struct net_wlan_capabilities *out);
    int (*poll_info)(void *context, struct net_wlan_event *out, struct net_wlan_ies *ies);
    void (*enable)(void *context);
    /* Optional asynchronous key admission with NET_WLAN_KEY_RESULT completion.
     * Zero admits a copied operation. Negative errno leaves hardware untouched.
     * No provider callback waits for firmware or retains the borrowed request. */
    int (*key)(void *context, const struct net_wlan_key_request *request);
    /* Optional generation-bound external authentication, copied on admission. */
    int (*auth)(void *context, const struct net_wlan_auth_request *request);
};

/** @brief Readable station state owned by the associated network interface. */
struct net_wlan_station {
    struct net_wlan_capabilities capabilities;
    uint64_t deadline_ms, association, stop_retry_ms, key_token, key_deadline_ms;
    struct net_wlan_request pending, stopping;
    struct net_wlan_bss connected;
    struct net_wlan_bss authenticating;
    struct net_wlan_bss scan[NET_WLAN_BSS_MAX], staged[NET_WLAN_BSS_MAX];
    struct net_wlan_ies scan_ies[NET_WLAN_BSS_MAX], staged_ies[NET_WLAN_BSS_MAX], incoming_ies;
    uint32_t scan_count, staged_count, generation, owner_port;
    bool controlled_port, authorized, external_auth;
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

/** @brief Admit a copied asynchronous key operation while pinning its provider.
 * @param ifindex Stable station identity. @param request Borrowed operation.
 * @return Zero or negative errno, including EOPNOTSUPP for a missing callback.
 */
int netdev_wlan_key(uint32_t ifindex, const struct net_wlan_key_request *request);

/** @brief Pin the provider and copy an external-auth operation into its mailbox.
 * @param ifindex Live station index. @param request Borrowed operation/frame.
 * @return Zero or negative errno, with no firmware wait or retained frame pointer.
 */
int netdev_wlan_auth(uint32_t ifindex, const struct net_wlan_auth_request *request);

/** @brief Dequeue one station event while pinning its provider.
 * @param ifindex Stable device identity. @param out Writable event buffer.
 * @return Provider result or -ENODEV.
 */
int netdev_wlan_poll(uint32_t ifindex, struct net_wlan_event *out);

/** @brief Dequeue one station event and its atomic optional information elements.
 * @param ifindex Stable device identity. @param out Required event output.
 * @param ies Required off-stack IE output, both lengths cleared before calling provider.
 * @return One event, zero when empty or a negative errno. Pins the provider and
 * uses its event-only callback when poll_info is absent.
 */
int netdev_wlan_poll_info(uint32_t ifindex, struct net_wlan_event *out, struct net_wlan_ies *ies);

/** @brief Copy immutable radio capabilities while pinning the provider.
 * @param ifindex Stable device identity. @param out Writable capabilities.
 * @return Zero or a negative errno.
 */
int netdev_wlan_capabilities(uint32_t ifindex, struct net_wlan_capabilities *out);

/** @brief Notify a pinned station provider of an administrative down-to-up transition.
 * @param ifindex Stable identity. Missing providers and optional callbacks are ignored.
 * Queues recovery without waiting for hardware or changing the association.
 */
void netdev_wlan_enable(uint32_t ifindex);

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

/** @brief Cancel a socket-owned join or association when its final OFD closes.
 * @param ns Socket's retained network namespace. @param port Bound generic-netlink port.
 * Preserves administrative state and retries provider cancellation through service.
 * Must run under network execution ownership before the port can be reused.
 */
void net_wlan_owner_released(struct net_namespace *ns, uint32_t port);

/** @brief Authorize or close the associated peer's IEEE 802.1X controlled port.
 * @param iface Live station under network execution ownership.
 * @param bssid Required six-byte peer identity. @param authorized Requested state.
 * @return Zero, -ENOTCONN or -ENOENT. Changes IPv6 readiness and route notifications.
 */
int net_wlan_authorize(struct net_interface *iface, const uint8_t bssid[6], bool authorized);

/** @brief Gate Ethernet delivery through the current association's controlled port.
 * @param station Station state, NULL for a wired interface.
 * @param frame Borrowed Ethernet frame. @param length Readable frame bytes.
 * @return True for an authorized port or an EAPOL frame on an associated port.
 * Requires network execution ownership and performs no allocation or hardware I/O.
 */
bool net_wlan_frame_allowed(const struct net_wlan_station *station, const void *frame, uint32_t length);

/** @brief Start a user-authorized scan, association or disconnect.
 * @param iface Borrowed live station interface. @param request Command without token.
 * @return Zero on admission, or negative errno without changing pending state.
 * Scan operations receive a twenty-second service deadline. Association and
 * disconnect operations receive a five-second deadline. A provider may declare
 * a bounded CONNECT deadline that includes hardware discovery.
 */
int net_wlan_submit(struct net_interface *iface, const struct net_wlan_request *request);

/** @brief Submit one asynchronous key change against the current association.
 * @param iface Live station under network execution ownership.
 * @param request Checked operation, receives its unique token and association.
 * @return Zero on admission or negative errno. Only one key change may be
 * pending. Its five-second deadline closes the link on an uncertain outcome.
 */
int net_wlan_key_submit(struct net_interface *iface, struct net_wlan_key_request *request);

/** @brief Admit a generation-bound operation for the active external authentication.
 * @param iface Live station under network execution ownership.
 * @param request Checked operation, receives the pending CONNECT token.
 * @return Zero or negative errno. The provider copies all borrowed bytes before
 * return. An admitted status closes further external-auth admission until the
 * CONNECT completes. Privilege and socket selectors are checked by nl80211.
 */
int net_wlan_auth_submit(struct net_interface *iface, struct net_wlan_auth_request *request);

/** @brief Publish one reserved Linux key-command acknowledgement without allocation.
 * @param ns Borrowed station scope. @param ifindex Station identity.
 * @param token Unique admitted key operation. @param error Zero or negative errno.
 * A closed requesting socket or a stale token has no recipient.
 */
void netlink_wlan_key_complete(struct net_namespace *ns, uint32_t ifindex, uint64_t token, int error);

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
