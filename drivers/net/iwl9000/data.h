/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_DATA_H
#define RELIEFNT_IWL9000_DATA_H

#include "transport.h"

struct iwl9000_keys;

/** @brief Encapsulate one Ethernet frame for an infrastructure station.
 * @param station_mac Valid unicast MAC assigned to the station.
 * @param bssid Valid unicast BSSID of the current association.
 * @param ethernet Borrowed Ethernet frame including its 14-byte header and
 * a source address equal to station_mac.
 * @param ethernet_size Number of input bytes.
 * @param out_mpdu Separate writable output buffer for one three-address MPDU.
 * @param capacity Output buffer size in bytes.
 * @param out_size Required output length, cleared before validation.
 * @return Zero, -EINVAL for invalid arguments or addresses, -EBADMSG for a
 * truncated IEEE 802.3 payload, or -EMSGSIZE for excessive input or output.
 * EtherTypes use RFC 1042 SNAP, with the bridge-tunnel OUI for AARP/IPX.
 * Length-form Ethernet frames retain their LLC payload and omit MAC padding.
 * The caller passes the returned MPDU to the transport only while this BSSID
 * is current.
 */
int iwl9000_ethernet_encapsulate(const uint8_t station_mac[6], const uint8_t bssid[6],
                                 const void *ethernet, uint32_t ethernet_size,
                                 void *out_mpdu, uint32_t capacity, uint16_t *out_size);

/** @brief Decapsulate one checked API-46 infrastructure-station data MPDU.
 * @param station_mac Current station's valid unicast receive address.
 * @param bssid Current associated unicast AP address.
 * @param event Borrowed checked firmware notification and MQ payload.
 * @param ethernet Writable Ethernet frame output, separate from event storage.
 * @param capacity Output capacity.
 * @param out_size Required returned length, cleared before validation.
 * @return One for a copied Ethernet frame, zero for a filtered non-data or
 * bad-FCS/overrun MPDU, or negative errno for malformed or unsupported data.
 * It accepts From-DS three-address data, including QoS data without A-MSDU,
 * and trims the descriptor's hardware padding and MIC/FCS trailer length.
 * Protected or cipher-marked payloads return -EACCES. The caller owns
 * duplicate suppression and association lifetime. Fragments and A-MSDU
 * payloads return -EOPNOTSUPP. Error paths leave Ethernet storage untouched.
 */
int iwl9000_mpdu_decapsulate(const uint8_t station_mac[6], const uint8_t bssid[6],
                             const struct iwl9000_notification *event,
                             void *ethernet, uint32_t capacity, uint32_t *out_size);

/** @brief Decapsulate plain or hardware-authenticated CCMP data with replay checks.
 * @param station_mac Current unicast receive address. @param bssid Current AP.
 * @param event Checked MQ notification with retained CCMP IV and optional trailer.
 * @param keys Worker-owned current PTK/GTK slots, required.
 * @param ethernet Separate output buffer. @param capacity Writable bytes.
 * @param out_size Required length, cleared on every non-successful result.
 * @return One copied frame, zero for a filtered frame or negative errno.
 * Encrypted frames require CCM, DEC_DONE and MIC_OK, a valid key ID and ExtIV,
 * and a strictly increasing PN in their QoS/non-QoS replay queue. Advances the
 * counter only after complete framing/output validation. Preserves output and
 * replay counters on error. The station applies its plaintext/EAPOL policy.
 */
int iwl9000_mpdu_decapsulate_secure(const uint8_t station_mac[6], const uint8_t bssid[6],
                                    const struct iwl9000_notification *event,
                                    struct iwl9000_keys *keys, void *ethernet,
                                    uint32_t capacity, uint32_t *out_size);

#endif
