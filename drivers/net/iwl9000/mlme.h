/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_MLME_H
#define RELIEFNT_IWL9000_MLME_H

#include "context.h"

enum iwl9000_mlme_type {
    IWL9000_MLME_AUTHENTICATED = 1,
    IWL9000_MLME_ASSOCIATED,
    IWL9000_MLME_DISCONNECTED,
};

/** @brief A copied management response from the selected infrastructure AP. */
struct iwl9000_mlme_response {
    enum iwl9000_mlme_type type;
    uint16_t status, reason, aid, rates, basic_rates;
    uint16_t ie_length;
    uint8_t ies[NET_WLAN_ASSOC_IE_MAX];
};

/** @brief Extract bounded legacy rates, ERP and DTIM from a copied BSS.
 * @param bss Complete beacon/probe-response result, required.
 * @param out Required peer output, cleared on failure.
 * @return Zero or EINVAL/EBADMSG/EOPNOTSUPP. Rejects unsupported mandatory rates
 * and ambiguous duplicate IEs. A probe response may omit TIM, leaving DTIM zero
 * until a beacon refreshes it. Does not authorize transmission or association.
 */
int iwl9000_peer_parse(const struct iwl9000_bss *bss, struct iwl9000_peer *out);

/** @brief Build an open-system authentication request for the selected AP.
 * @param mac Immutable six-byte station address, required.
 * @param peer Checked peer, required.
 * @param frame Required caller-owned output, unchanged on failure.
 * @param capacity Writable bytes. @param out_size Required length, zero on failure.
 * @return Zero or EINVAL/EMSGSIZE. The transport assigns the non-QoS sequence.
 */
int iwl9000_mlme_authenticate(const uint8_t mac[6], const struct iwl9000_peer *peer,
                               void *frame, uint32_t capacity, uint16_t *out_size);

/** @brief Build a legacy open-network association request with negotiated rates.
 * @param mac Immutable six-byte station address, required.
 * @param peer Checked peer with binary SSID and supported rates, required.
 * @param frame Required caller-owned output, unchanged on failure.
 * @param capacity Writable bytes. @param out_size Required length, zero on failure.
 * @return Zero or EINVAL/EMSGSIZE/EACCES. Privacy-marked BSSes require the secured
 * association path. HT/VHT, QoS and aggregation are not advertised by this entry.
 */
int iwl9000_mlme_associate(const uint8_t mac[6], const struct iwl9000_peer *peer,
                            void *frame, uint32_t capacity, uint16_t *out_size);

/** @brief Build an association request with validated Linux security extensions.
 * @param mac Immutable station address. @param peer Previously matched AP.
 * @param security Required policy and copied association IEs.
 * @param frame Required output, unchanged on failure. @param capacity Writable bytes.
 * @param out_size Required length, cleared on failure.
 * @return Zero or a validation/capacity errno. Sets Privacy for WPA2 and appends
 * the exact checked RSN IEs. Advertises the supported legacy rates and PHY.
 */
int iwl9000_mlme_associate_secure(const uint8_t mac[6], const struct iwl9000_peer *peer,
                                   const struct net_wlan_connect_security *security,
                                   void *frame, uint32_t capacity, uint16_t *out_size);

/** @brief Build a local deauthentication before draining the AP's TX queue.
 * @param mac Immutable station address. @param peer Checked current peer.
 * @param reason Nonzero IEEE reason. @param frame Required output.
 * @param capacity Writable bytes. @param out_size Required length, zero on error.
 * @return Zero or EINVAL/EMSGSIZE, with output bytes unchanged on failure.
 */
int iwl9000_mlme_disconnect(const uint8_t mac[6], const struct iwl9000_peer *peer,
                             uint16_t reason, void *frame, uint32_t capacity, uint16_t *out_size);

/** @brief Decode open-system authentication, association or disconnection.
 * @param mac Immutable station MAC. @param peer Selected AP and channel.
 * @param event Borrowed firmware notification. @param out Required copied result.
 * @return One for a matching complete response, zero for unrelated/bad-CRC RX,
 * or a negative format/unsupported errno. Clears out on every other outcome.
 * Checks hardware padding/trailer, AP identity, receiver, fragment, channel,
 * AID and every association IE. Air-frame errors are drops at the caller.
 */
int iwl9000_mlme_receive(const uint8_t mac[6], const struct iwl9000_peer *peer,
                           const struct iwl9000_notification *event,
                           struct iwl9000_mlme_response *out);

#endif
