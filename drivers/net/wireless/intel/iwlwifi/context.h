/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_CONTEXT_H
#define RELIEFNT_IWL9000_CONTEXT_H

#include "receive.h"
#include "protocol.h"

#define IWL9000_LEGACY_RATES 12u
#define IWL9000_AP_STA_ID 0u

#define IWL9000_ASSOC_IE_MAX 512
#define IWL9000_CONNECT_PRIVACY BIT(0)
#define IWL9000_CONNECT_CONTROL_PORT_NO_ENCRYPT BIT(1)
#define IWL9000_CONNECT_EXTERNAL_AUTH BIT(2)

struct iwl9000_connect_security {
    u32 wpa_versions, auth_type, pairwise_cipher, group_cipher, akm_suite, mfp, flags;
    u16 ie_length;
    u8 ies[IWL9000_ASSOC_IE_MAX];
};

/** @brief Negotiated legacy station parameters, with timing from a checked beacon.
 * Rate bits use the firmware's CCK-then-OFDM order. AID excludes its two marker
 * bits. The owner refreshes timing when the AP's next beacon is received.
 */
struct iwl9000_peer {
    struct iwl9000_bss_info bss;
    uint64_t tsf;
    uint32_t system_time;
    uint16_t rates, basic_rates, aid;
    uint8_t dtim_period, dtim_count;
    bool protection, short_preamble, short_slot, mfp;
};

/** @brief Worker-owned firmware resources for one infrastructure association.
 * Resources acquired before a failure remain recorded until confirmed STOP.
 * The immutable firmware/NVM/profile and this storage outlive all callbacks.
 */
struct iwl9000_context {
    struct iwl9000_transport *transport;
    const struct iwl9000_firmware *firmware;
    const struct iwl9000_nvm *nvm;
    const struct iwl9000_regulatory *profile;
    iwl9000_notification_fn previous;
    void *previous_context;
    struct iwl9000_peer peer;
    struct iwm_time_event_resp time_event_response;
    struct iwm_time_event_notif time_event_notification;
    uint32_t time_event_action;
    uint32_t time_event_id, early_id, early_actions;
    uint8_t phy_version, channel_version, mac_version, station_version;
    uint8_t binding_version, quota_version, queue, color;
    bool ready, phy_active, mac_active, bound, station_active, associated;
    bool time_event_active, time_event_started, time_event_ended, time_event_adding, early_event;
    bool time_event_response_received, time_event_notification_received;
    int time_event_error;
};

/** @brief Validate context ABIs and enable the retained nonaggregated client queue.
 * @param context Required zeroed off-stack state retained until detach.
 * @param transport Exclusive command-ready runtime transport.
 * @param firmware Retained API-46 firmware metadata.
 * @param nvm Retained checked station identity and antenna masks.
 * @param profile Retained mutable current geographic permissions.
 * @return Zero or a version, queue or transport errno. Installs a nonblocking
 * time-event consumer after queue admission. Requires STOP after a partial
 * hardware failure. All subsequent calls are serialized by one worker.
 */
int iwl9000_context_initialize(struct iwl9000_context *context,
                                struct iwl9000_transport *transport,
                                const struct iwl9000_firmware *firmware,
                                const struct iwl9000_nvm *nvm,
                                const struct iwl9000_regulatory *profile);

/** @brief Add a 20 MHz PHY, unassociated MAC, binding and AP station.
 * @param context Initialized exclusive context with no active resources.
 * @param peer Validated AP parameters with a nonempty supported rate set.
 * @return Zero after a checked rate table and protected-session UID response or
 * negative errno. The owner waits for time_event_started before sending MLME
 * and handles time_event_error as a failed join with ordinary context teardown.
 * Errors after the first firmware mutation fail the transport and retain all
 * resource flags for STOP. No association or carrier is published here.
 */
int iwl9000_context_open(struct iwl9000_context *context, const struct iwl9000_peer *peer);

/** @brief Apply AID/DTIM, negotiated retry rates, multicast, power and time quota.
 * @param context Exclusive open context after authentication and association.
 * @param peer Checked associated AP parameters with AID 1 through 2007.
 * @return Zero after every firmware acknowledgement or negative errno. Requires
 * matching BSSID/frequency and a valid DTIM. Carrier publication follows this
 * call. Failure closes transport admission and retains resources for STOP.
 */
int iwl9000_context_associate(struct iwl9000_context *context, const struct iwl9000_peer *peer);

/** @brief Drain TX, remove session protection and retire association contexts.
 * @param context Exclusive initialized context with external TX admission closed.
 * @return Zero after all removals, otherwise a negative errno requiring STOP.
 * Retains queue DMA for reuse. A two-second flush timeout prevents removing a
 * station while firmware still owns its frames. Successful repeated close is
 * harmless. No resource is forgotten after an unsuccessful command.
 */
int iwl9000_context_close(struct iwl9000_context *context);

/** @brief Restore the preceding consumer after its outer consumer has detached.
 * @param context Retained context after serialized transport STOP, nullable.
 * Does not stop hardware or free DMA. Call before reinitializing its storage.
 */
void iwl9000_context_detach(struct iwl9000_context *context);

#endif
