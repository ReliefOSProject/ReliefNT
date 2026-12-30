/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_SCAN_H
#define RELIEFNT_IWL9000_SCAN_H

#include "receive.h"

#define IWL9000_SCAN_RESULTS 16

/** @brief One worker-owned UMAC scan slot and its copied BSS cache.
 * All entry points and notification delivery are serialized by the transport
 * owner. Firmware UID zero is reserved until completion or a confirmed STOP.
 * The caller retains this object, NVM, firmware and profile through detach.
 */
struct iwl9000_scan {
    struct iwl9000_transport *transport;
    const struct iwl9000_firmware *firmware;
    const struct iwl9000_nvm *nvm;
    struct iwl9000_regulatory *profile;
    iwl9000_notification_fn previous;
    void *previous_context;
    struct iwl9000_scan_target target;
    struct iwl9000_bss results[IWL9000_SCAN_RESULTS], candidate;
    uint8_t command[IWL9000_COMMAND_MAX];
    uint64_t token, deadline_us;
    uint32_t count, dropped, regulatory_generation;
    uint8_t request_version, config_version, station_version;
    bool extended_tail, configured, active, aborting, done, regulatory_pending;
    uint16_t pending_mcc;
    uint8_t pending_source;
    int error;
};

/** @brief Admit the auxiliary station and configure the checked UMAC scan ABI.
 * @param scan Required zeroed off-stack storage, retained through detach.
 * @param transport Exclusive command-ready runtime transport.
 * @param firmware Immutable retained firmware metadata.
 * @param nvm Checked retained identity and antenna masks.
 * @param profile Mutable retained current geographic profile.
 * @return Zero after auxiliary queue, station and scan configuration, otherwise
 * a negative errno. Installs a chained nonblocking notification consumer.
 * MCC changes immediately revoke the profile and close scan admission. A
 * failure retains every acquired firmware resource until explicit STOP.
 */
int iwl9000_scan_initialize(struct iwl9000_scan *scan, struct iwl9000_transport *transport,
                              const struct iwl9000_firmware *firmware, const struct iwl9000_nvm *nvm,
                              struct iwl9000_regulatory *profile);

/** @brief Submit one foreground scan with a binary optional SSID filter.
 * @param scan Configured exclusive runtime scanner.
 * @param target Optional frequency, BSSID and SSID filters, required.
 * @param token Nonzero caller generation retained through completion.
 * @return Zero on firmware admission or a negative errno. Completion can arrive
 * before the synchronous command acknowledgement. New admission clears the
 * previous completed cache. Active scans return EBUSY without changing it.
 * Disabled channels are excluded and passive/radar channels never get a
 * directed-probe bitmap. UID zero is reused only after its completion drains.
 */
int iwl9000_scan_start(struct iwl9000_scan *scan, const struct iwl9000_scan_target *target, uint64_t token);

/** @brief Request cancellation while retaining the slot until its completion.
 * @param scan Exclusive initialized scanner.
 * @return Zero if idle, already cancelling or accepted, otherwise negative
 * errno. The caller continues transport drains and checks the deadline.
 */
int iwl9000_scan_abort(struct iwl9000_scan *scan);

/** @brief Expire a missing scan/abort completion without reusing its UID.
 * @param scan Exclusive initialized scanner after a bounded receive drain.
 * @return Zero or ETIMEDOUT. Expiry fails the transport and publishes a failed
 * completed scan. Only STOP and reinitialization can reopen the firmware slot.
 */
int iwl9000_scan_check_timeout(struct iwl9000_scan *scan);

/** @brief Apply pending MCC updates and reconfigure scans under current rights.
 * @param scan Exclusive initialized runtime scanner serviced by its worker.
 * @return Zero once stable, EINPROGRESS while awaiting an active scan's abort,
 * EAGAIN after three concurrent changes, or a command/profile errno. Revokes
 * permissions on failure. The caller drains RX and checks the abort deadline
 * between EINPROGRESS results. No firmware slot is reused before completion.
 */
int iwl9000_scan_refresh_regulatory(struct iwl9000_scan *scan);

/** @brief Restore the preceding consumer after serialized receive shutdown.
 * @param scan Stable retained scanner, nullable.
 * @param transport Its stopped exclusive transport, nullable.
 * Does not stop hardware or release DMA. Call before overwriting scan storage.
 */
void iwl9000_scan_detach(struct iwl9000_scan *scan, struct iwl9000_transport *transport);

#endif
