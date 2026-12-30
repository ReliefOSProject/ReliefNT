/* SPDX-License-Identifier: Apache-2.0 */
#include "mlme.h"
#include "security.h"
#include "protocol.h"
#include <linux/errno.h>

#define MLME_CAP_ESS 0x0001u
#define MLME_CAP_IBSS 0x0002u
#define MLME_CAP_PRIVACY 0x0010u
#define MLME_CAP_SHORT_PREAMBLE 0x0020u
#define MLME_CAP_SHORT_SLOT 0x0400u
#define MLME_RATE_MASK ((1u << IWL9000_LEGACY_RATES) - 1u)

static const uint8_t legacy_rates[IWL9000_LEGACY_RATES] = {2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108};

/** @brief Load a little-endian field without alignment assumptions.
 * @param data Two readable bytes. @return Host-order value.
 */
static uint16_t mlme_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | (uint16_t)data[1] << 8;
}

/** @brief Check a required nonzero unicast station/AP address.
 * @param mac Six readable bytes. @return True for a usable address.
 */
static bool mlme_address(const uint8_t mac[6])
{
    static const uint8_t empty[6];
    return mac && !(mac[0] & 1u) && __builtin_memcmp(mac, empty, 6);
}

/** @brief Validate parameters used by the management-frame builders.
 * @param mac Station address. @param peer Selected AP parameters.
 * @return True for bounded identity, SSID and rate fields.
 */
static bool mlme_valid_peer(const uint8_t mac[6], const struct iwl9000_peer *peer)
{
    return mlme_address(mac) && peer && mlme_address(peer->bss.network.bssid) &&
           peer->bss.network.frequency && peer->bss.network.ssid_len <= IEEE80211_MAX_SSID_LEN &&
           peer->rates && !(peer->rates & ~MLME_RATE_MASK) && !(peer->basic_rates & ~peer->rates);
}

/** @brief Parse a rate IE while rejecting unsupported mandatory modulation.
 * @param data Borrowed rate bytes. @param size Rate count.
 * @param band5 Whether CCK is prohibited. @param rates Accumulated supported mask.
 * @param basic Accumulated basic mask. @return Zero or EOPNOTSUPP.
 */
static int mlme_rates(const uint8_t *data, unsigned size, bool band5,
                       uint16_t *rates, uint16_t *basic)
{
    for (unsigned i = 0; i < size; ++i) {
        unsigned rate = 0;
        while (rate < IWL9000_LEGACY_RATES && legacy_rates[rate] != (data[i] & 0x7fu)) ++rate;
        if (rate == IWL9000_LEGACY_RATES || (band5 && rate < 4)) {
            if (data[i] & 0x80u) return -EOPNOTSUPP;
            continue;
        }
        *rates |= 1u << rate;
        if (data[i] & 0x80u) *basic |= 1u << rate;
    }
    return 0;
}

/** @brief Parse common supported-rate IEs and optional beacon timing/ERP fields.
 * @param ies Complete borrowed IE stream. @param size Exact bytes.
 * @param band5 Whether CCK is prohibited. @param peer Mutable local parsed peer.
 * @return Zero or a format/unsupported errno. Requires Supported Rates once.
 */
static int mlme_information(const uint8_t *ies, unsigned size, bool band5,
                             struct iwl9000_peer *peer)
{
    bool seen_rates = false, seen_extended = false, seen_tim = false, seen_erp = false;
    peer->rates = peer->basic_rates = 0;
    for (unsigned offset = 0; offset < size;) {
        if (size - offset < 2 || ies[offset + 1] > size - offset - 2) return -EBADMSG;
        const uint8_t *ie = ies + offset;
        unsigned length = ie[1];
        int rc = 0;
        switch (ie[0]) {
        case 1:
            if (seen_rates || !length || length > 8) return -EBADMSG;
            seen_rates = true;
            rc = mlme_rates(ie + 2, length, band5, &peer->rates, &peer->basic_rates);
            break;
        case 50:
            if (seen_extended || !length) return -EBADMSG;
            seen_extended = true;
            rc = mlme_rates(ie + 2, length, band5, &peer->rates, &peer->basic_rates);
            break;
        case 5:
            if (seen_tim || length < 4 || !ie[3] || ie[2] >= ie[3]) return -EBADMSG;
            seen_tim = true;
            peer->dtim_count = ie[2];
            peer->dtim_period = ie[3];
            break;
        case 42:
            if (seen_erp || length != 1) return -EBADMSG;
            seen_erp = true;
            peer->protection = (ie[2] & 2u) != 0;
            break;
        default:
            break;
        }
        if (rc) return rc;
        offset += 2 + length;
    }
    return seen_rates && peer->rates ? 0 : -EBADMSG;
}

/** @copydoc iwl9000_peer_parse */
int iwl9000_peer_parse(const struct iwl9000_bss *bss, struct iwl9000_peer *out)
{
    if (out) __builtin_memset(out, 0, sizeof(*out));
    if (!bss || !out || bss->ie_size > sizeof(bss->ies) || !bss->bss.beacon_interval ||
        bss->bss.network.ssid_len > IEEE80211_MAX_SSID_LEN || !mlme_address(bss->bss.network.bssid))
        return -EINVAL;
    if (!(bss->bss.capability & MLME_CAP_ESS) || (bss->bss.capability & MLME_CAP_IBSS))
        return -EOPNOTSUPP;
    struct iwl9000_peer peer = {
        .bss = bss->bss, .tsf = bss->tsf, .system_time = bss->system_time,
        .short_preamble = (bss->bss.capability & MLME_CAP_SHORT_PREAMBLE) != 0,
        .short_slot = (bss->bss.capability & MLME_CAP_SHORT_SLOT) != 0,
    };
    int rc = mlme_information(bss->ies, bss->ie_size, bss->bss.network.frequency > 2500, &peer);
    if (rc) return rc;
    *out = peer;
    return 0;
}

/** @brief Initialize a checked three-address management header.
 * @param frame Complete writable header. @param subtype Management subtype.
 * @param mac Station MAC. @param peer Selected AP.
 */
static void mlme_header(uint8_t *frame, uint8_t subtype, const uint8_t mac[6],
                         const struct iwl9000_peer *peer)
{
    __builtin_memset(frame, 0, 24);
    frame[0] = subtype;
    __builtin_memcpy(frame + 4, peer->bss.network.bssid, 6);
    __builtin_memcpy(frame + 10, mac, 6);
    __builtin_memcpy(frame + 16, peer->bss.network.bssid, 6);
}

/** @copydoc iwl9000_mlme_authenticate */
int iwl9000_mlme_authenticate(const uint8_t mac[6], const struct iwl9000_peer *peer,
                               void *frame, uint32_t capacity, uint16_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!frame || !out_size || !mlme_valid_peer(mac, peer)) return -EINVAL;
    if (capacity < 30) return -EMSGSIZE;
    uint8_t *bytes = frame;
    mlme_header(bytes, 0xb0, mac, peer);
    __builtin_memset(bytes + 24, 0, 6);
    bytes[26] = 1;
    *out_size = 30;
    return 0;
}

/** @copydoc iwl9000_mlme_associate_secure */
int iwl9000_mlme_associate_secure(const uint8_t mac[6], const struct iwl9000_peer *peer,
                                   const struct iwl9000_connect_security *security,
                                   void *frame, uint32_t capacity, uint16_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!frame || !out_size || !mlme_valid_peer(mac, peer)) return -EINVAL;
    int rc = iwl9000_security_validate(security);
    if (rc) return rc;
    if (!!(peer->bss.capability & MLME_CAP_PRIVACY) != !!security->wpa_versions) return -EACCES;
    unsigned count = 0;
    for (unsigned i = 0; i < IWL9000_LEGACY_RATES; ++i)
        if (peer->rates & (1u << i)) ++count;
    unsigned length = 28 + 2 + peer->bss.network.ssid_len + 2 + count + (count > 8 ? 2 : 0) +
                      security->ie_length;
    if (length > capacity) return -EMSGSIZE;
    uint8_t *bytes = frame;
    mlme_header(bytes, 0, mac, peer);
    uint16_t capability = MLME_CAP_ESS;
    if (security->wpa_versions) capability |= MLME_CAP_PRIVACY;
    if (peer->short_preamble) capability |= MLME_CAP_SHORT_PREAMBLE;
    if (peer->short_slot) capability |= MLME_CAP_SHORT_SLOT;
    bytes[24] = capability;
    bytes[25] = capability >> 8;
    bytes[26] = 10;
    bytes[27] = 0;
    bytes[28] = 0;
    bytes[29] = peer->bss.network.ssid_len;
    __builtin_memcpy(bytes + 30, peer->bss.network.ssid, peer->bss.network.ssid_len);
    unsigned offset = 30 + peer->bss.network.ssid_len;
    bytes[offset++] = 1;
    bytes[offset++] = count > 8 ? 8 : count;
    unsigned emitted = 0;
    for (unsigned i = 0; i < IWL9000_LEGACY_RATES; ++i) {
        if (!(peer->rates & (1u << i))) continue;
        if (emitted == 8) {
            bytes[offset++] = 50;
            bytes[offset++] = count - 8;
        }
        bytes[offset++] = legacy_rates[i] | (peer->basic_rates & (1u << i) ? 0x80u : 0);
        ++emitted;
    }
    __builtin_memcpy(bytes + offset, security->ies, security->ie_length);
    *out_size = (uint16_t)length;
    return 0;
}

/** @copydoc iwl9000_mlme_associate */
int iwl9000_mlme_associate(const uint8_t mac[6], const struct iwl9000_peer *peer,
                            void *frame, uint32_t capacity, uint16_t *out_size)
{
    static const struct iwl9000_connect_security open;
    return iwl9000_mlme_associate_secure(mac, peer, &open, frame, capacity, out_size);
}

/** @copydoc iwl9000_mlme_disconnect */
int iwl9000_mlme_disconnect(const uint8_t mac[6], const struct iwl9000_peer *peer,
                             uint16_t reason, void *frame, uint32_t capacity, uint16_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!frame || !out_size || !reason || !mlme_valid_peer(mac, peer)) return -EINVAL;
    if (capacity < 26) return -EMSGSIZE;
    uint8_t *bytes = frame;
    mlme_header(bytes, 0xc0, mac, peer);
    bytes[24] = reason;
    bytes[25] = reason >> 8;
    *out_size = 26;
    return 0;
}

/** @copydoc iwl9000_mlme_receive */
int iwl9000_mlme_receive(const uint8_t mac[6], const struct iwl9000_peer *peer,
                           const struct iwl9000_notification *event,
                           struct iwl9000_mlme_response *out)
{
    if (out) __builtin_memset(out, 0, sizeof(*out));
    if (!out || !event || (!event->data && event->size) || !mlme_valid_peer(mac, peer))
        return -EINVAL;
    if (event->group || event->opcode != IWM_REPLY_RX_MPDU_CMD) return 0;
    if (event->size < sizeof(struct iwm_rx_mpdu_desc)) return -EBADMSG;
    struct iwm_rx_mpdu_desc descriptor;
    __builtin_memcpy(&descriptor, event->data, sizeof(descriptor));
    const uint16_t valid = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK;
    if ((descriptor.status & valid) != valid) return 0;
    if (descriptor.mpdu_len > event->size - sizeof(descriptor) || descriptor.mpdu_len < 24)
        return -EBADMSG;
    const uint8_t *frame = event->data + sizeof(descriptor);
    if (frame[0] != 0xb0 && frame[0] != 0x10 && frame[0] != 0xc0 && frame[0] != 0xa0) return 0;
    if (__builtin_memcmp(frame + 10, peer->bss.network.bssid, 6) ||
        __builtin_memcmp(frame + 16, peer->bss.network.bssid, 6)) return 0;
    static const uint8_t broadcast[6] = {255, 255, 255, 255, 255, 255};
    if (__builtin_memcmp(frame + 4, mac, 6) &&
        ((frame[0] != 0xc0 && frame[0] != 0xa0) || __builtin_memcmp(frame + 4, broadcast, 6)))
        return 0;
    if ((frame[1] & 0xc7u) || (frame[22] & 15u) ||
        (descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_AMSDU) ||
        (descriptor.status & IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK)) return -EBADMSG;
    uint32_t channel = peer->bss.network.frequency == 2484 ? 14 :
                       peer->bss.network.frequency < 2500 ? (peer->bss.network.frequency - 2407) / 5 :
                       (peer->bss.network.frequency - 5000) / 5;
    if (descriptor.v1.channel != channel) return 0;
    unsigned offset = 24 + (descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_PAD ? 2 : 0);
    unsigned trailer = (descriptor.mac_flags1 & IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_MASK) >>
                        IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_SHIFT;
    if (descriptor.mpdu_len < offset + trailer) return -EBADMSG;
    unsigned size = descriptor.mpdu_len - offset - trailer;
    const uint8_t *body = frame + offset;
    struct iwl9000_mlme_response response = {0};
    if (frame[0] == 0xb0) {
        if (size != 6) return -EBADMSG;
        if (mlme_le16(body) || mlme_le16(body + 2) != 2) return 0;
        response.type = IWL9000_MLME_AUTHENTICATED;
        response.status = mlme_le16(body + 4);
    } else if (frame[0] == 0x10) {
        if (size < 6) return -EBADMSG;
        if (size - 6 > sizeof(response.ies)) return -EMSGSIZE;
        response.type = IWL9000_MLME_ASSOCIATED;
        response.status = mlme_le16(body + 2);
        if (!response.status) {
            uint16_t aid = mlme_le16(body + 4);
            if ((aid & 0xc000u) != 0xc000u || !(aid & 0x3fffu) || (aid & 0x3fffu) > 2007)
                return -EBADMSG;
            struct iwl9000_peer negotiated = {0};
            int rc = mlme_information(body + 6, size - 6, channel > 14, &negotiated);
            if (rc) return rc;
            if (negotiated.basic_rates & ~peer->rates) return -EOPNOTSUPP;
            response.aid = aid & 0x3fffu;
            response.rates = negotiated.rates & peer->rates;
            response.basic_rates = negotiated.basic_rates;
            if (!response.rates) return -EOPNOTSUPP;
        } else {
            for (unsigned i = 6; i < size;) {
                if (size - i < 2 || body[i + 1] > size - i - 2) return -EBADMSG;
                i += 2 + body[i + 1];
            }
        }
        response.ie_length = size - 6;
        __builtin_memcpy(response.ies, body + 6, response.ie_length);
    } else {
        if (size != 2 || !mlme_le16(body)) return -EBADMSG;
        response.type = IWL9000_MLME_DISCONNECTED;
        response.reason = mlme_le16(body);
    }
    *out = response;
    return 1;
}
