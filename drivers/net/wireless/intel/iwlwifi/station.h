/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_STATION_H
#define RELIEFNT_IWL9000_STATION_H

#include "radio.h"
#include "mlme.h"
#include "key.h"
#include "pmf.h"
#include <net/cfg80211.h>

struct iwl9000_mlme_request {
    u64 token;
    enum nl80211_commands command;
    u16 reason;
    struct iwl9000_scan_target target;
    struct iwl9000_connect_security security;
};

#define IWL9000_STATION_SLOTS 32u
#define IWL9000_ETHERNET_MAX 1514u
#define IWL9000_AUTH_TX_SLOTS 4u

/** @brief One copied external-auth MPDU with no borrowed userspace storage. */
struct iwl9000_auth_frame {
    uint32_t length;
    uint8_t bytes[IEEE80211_MAX_DATA_LEN];
};

enum iwl9000_station_phase {
    IWL9000_STATION_IDLE,
    IWL9000_STATION_SCAN,
    IWL9000_STATION_AUTH,
    IWL9000_STATION_ASSOC,
    IWL9000_STATION_BEACON,
    IWL9000_STATION_CONNECTED,
    IWL9000_STATION_FAILED,
};

/** @brief A copied Ethernet packet bound to one association generation. */
struct iwl9000_station_frame {
    uint64_t association;
    uint32_t size;
    uint8_t bytes[IWL9000_ETHERNET_MAX];
};

/** @brief One serialized station worker and its nonblocking provider mailboxes.
 * lock covers request/Ethernet rings, online/closing and the published
 * association, associated_bssid and external-auth mailboxes. mac and
 * channel_mask are immutable after initialization.
 * The transport, context, phase, deadlines and peer are exclusive to the worker.
 * Notification callbacks execute on that worker, including during commands.
 * This off-stack storage and all referenced firmware/radio objects outlive IRQ,
 * worker and provider callback drains. No callback retains borrowed DMA bytes.
 */
struct iwl9000_station {
    struct iwl9000_radio *radio;
    struct iwl9000_transport *transport;
    const struct iwl9000_firmware *firmware;
    struct iwl9000_context context;
    iwl9000_notification_fn previous;
    void *previous_context;
    spinlock_t lock;
    struct iwl9000_mlme_request mailbox, current;
    struct net_device *netdev;
    struct cfg80211_scan_request *scan_request;
    u64 sequence;
    bool abort_scan;
    struct iwl9000_keys keys;
    struct iwl9000_pmf pmf;
    struct iwl9000_auth_frame auth_frames[IWL9000_AUTH_TX_SLOTS];
    struct iwl9000_peer auth_peer;
    uint64_t auth_token;
    uint32_t auth_read, auth_count;
    uint16_t auth_status;
    uint8_t auth_pmkid[16];
    bool auth_status_pending, auth_has_pmkid;
    struct iwl9000_station_frame transmit[IWL9000_STATION_SLOTS], receive[IWL9000_STATION_SLOTS];
    struct iwl9000_station_frame tx_scratch;
    struct iwl9000_bss bss_scratch;
    struct iwl9000_peer peer;
    struct iwl9000_mlme_response response;
    struct iwl9000_connect_security security;
    uint16_t association_ie_length, selected_index;
    uint8_t association_ies[IWL9000_ASSOC_IE_MAX + 64];
    uint8_t mpdu[IWL9000_TX_FRAME_MAX], ethernet[IWL9000_ETHERNET_MAX];
    uint8_t mac[6], associated_bssid[6];
    uint64_t association, connection_token, channel_mask, deadline_us, last_beacon_us;
    uint32_t tx_read, tx_count, rx_read, rx_count;
    uint32_t dropped_frames;
    uint16_t receive_sequence[17];
    uint32_t receive_sequence_valid;
    enum iwl9000_station_phase phase;
    bool attached, response_pending, auth_sent, closing, online;
};

/** @brief Admit the AP context queue and install the station's RX consumer.
 * @param station Required zeroed off-stack storage retained through detach.
 * @param radio Initialized runtime radio, required and retained.
 * @param transport Exclusive command-ready runtime transport.
 * @param firmware Retained parsed firmware.
 * @return Zero or a context errno. Called once under init admission. All later
 * hardware/MLME service is serialized by one worker. Does not publish a netdev.
 */
int iwl9000_station_initialize(struct iwl9000_station *station, struct iwl9000_radio *radio,
                                struct iwl9000_transport *transport,
                                const struct iwl9000_firmware *firmware);

/** @brief Copy one nonblocking scan/connect/disconnect request into its mailbox.
 * @param station Live retained controller. @param request Bounded command/token.
 * @return Zero on admission or EINVAL/EBUSY/ENETDOWN. Disconnect closes Ethernet
 * admission immediately and may cancel a pending operation. The caller queues
 * the owner worker after success. No firmware command or wait occurs here.
 */
int iwl9000_station_submit(struct iwl9000_station *station, const struct iwl9000_mlme_request *request);

/** @brief Complete a requested scan once after the firmware has stopped using it. */
void iwl9000_scan_complete(struct iwl9000_station *station, bool aborted);

/** @brief Drain bounded RX, advance MLME and copy queued Ethernet to firmware.
 * @param station Exclusive worker controller.
 * @return Zero or a fatal transport errno requiring STOP/reinitialization.
 * Scans use their existing twenty-second deadline. Connect includes discovery
 * and then a five-second MLME deadline. Delivers completion only after context
 * acknowledgements. Notifications never reenter synchronous commands.
 */
int iwl9000_station_service(struct iwl9000_station *station);

/** @brief STOP and rebuild INIT/runtime and station contexts using retained DMA.
 * @param station Failed exclusive worker controller with provider output retained.
 * @param scratch Retained off-stack NVM scratch. @param capacity Scratch bytes.
 * @param aspm_l1 Original PCIe link bit. @return Zero or STOP/boot/context errno.
 * Never forgets unsafe DMA after a failed STOP. Provider admission stays closed
 * until the complete reinitialization succeeds. Existing failure events survive.
 */
int iwl9000_station_restart(struct iwl9000_station *station, void *scratch,
                             uint32_t capacity, bool aspm_l1);

/** @brief Queue a copied MTU-1500 Ethernet packet for the current association.
 * @param station Retained controller. @param frame Borrowed Ethernet bytes.
 * @param size Complete bytes. @return Zero or validation/ENETDOWN/ENOBUFS.
 * The caller queues the owner worker after successful admission.
 */
int iwl9000_station_send(struct iwl9000_station *station, const void *frame, uint32_t size);

/** @brief Dequeue one Ethernet packet belonging to the current association.
 * @param station Retained controller. @param frame Required writable output.
 * @param capacity Writable bytes. @param out_size Required length, zero on error.
 * @return One, zero if empty, or EINVAL/EMSGSIZE. Stale generations are retired.
 */
int iwl9000_station_receive(struct iwl9000_station *station, void *frame,
                             uint32_t capacity, uint32_t *out_size);

/** @brief Read published carrier under the provider mailbox lock.
 * @param station Retained controller. @return True for a current association.
 */
bool iwl9000_station_ready(struct iwl9000_station *station);

/** @brief Close provider admission before IRQ/work cancellation and STOP.
 * @param station Stable retained controller. IRQ/task safe, allocation-free.
 */
void iwl9000_station_cancel(struct iwl9000_station *station);

/** @brief Detach notification consumers after worker drain and confirmed STOP.
 * @param station Exclusive stopped controller. Retains copied provider events.
 */
void iwl9000_station_detach(struct iwl9000_station *station);

#endif
