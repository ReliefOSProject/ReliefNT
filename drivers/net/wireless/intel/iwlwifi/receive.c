/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Intel MQ descriptor and padding handling follow OpenBSD iwm. See LICENSE.iwm. */
#include "receive.h"
#include "transport_internal.h"

_Static_assert(sizeof(struct iwm_rx_mpdu_desc) == 48, "API-46 MQ MPDU descriptor");

/** @brief Look up an enabled channel in an immutable current profile.
 * @param profile Checked current profile. @param number Firmware channel number.
 * @return The permitted channel or NULL.
 */
static const struct iwl9000_nvm_channel *receive_channel(const struct iwl9000_regulatory *profile,
                                                         uint8_t number)
{
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i)
        if (profile->channels[i].enabled && profile->channels[i].number == number)
            return &profile->channels[i];
    return NULL;
}

/** @copydoc iwl9000_receive_bss */
int iwl9000_receive_bss(const struct iwl9000_regulatory *profile,
                         const struct iwl9000_notification *event, struct iwl9000_bss *out)
{
    if (out) __builtin_memset(out, 0, sizeof(*out));
    if (!profile || !event || !out || (!event->data && event->size)) return -EINVAL;
    if (!profile->ready || event->group || event->opcode != IWM_REPLY_RX_MPDU_CMD) return 0;
    if (event->size < sizeof(struct iwm_rx_mpdu_desc)) return -EBADMSG;
    struct iwm_rx_mpdu_desc descriptor;
    __builtin_memcpy(&descriptor, event->data, sizeof(descriptor));
    const uint16_t good = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK;
    if ((descriptor.status & good) != good) return 0;
    uint32_t length = descriptor.mpdu_len;
    if (length > event->size - sizeof(descriptor) || length < sizeof(struct ieee80211_frame))
        return -EBADMSG;
    const uint8_t *frame = event->data + sizeof(descriptor);
    if (frame[0] != IEEE80211_STYPE_BEACON && frame[0] != IEEE80211_STYPE_PROBE_RESP) return 0;
    if ((frame[1] & 0xc7u) || (frame[22] & 15u) ||
        (descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_AMSDU) ||
        (descriptor.status & IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK))
        return -EBADMSG;
    unsigned address_bits = 0;
    for (unsigned i = 16; i < 22; ++i) address_bits |= frame[i];
    if (!address_bits || (frame[16] & 1u)) return -EBADMSG;
    const struct iwl9000_nvm_channel *channel = receive_channel(profile, descriptor.v1.channel);
    if (!channel) return 0;
    unsigned energy = descriptor.v1.energy_a;
    if (!energy || (descriptor.v1.energy_b && descriptor.v1.energy_b < energy))
        energy = descriptor.v1.energy_b;
    if (!energy || energy > 127) return 0;
    uint32_t body_offset = sizeof(struct ieee80211_frame);
    if (descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_PAD) body_offset += 2;
    uint32_t trailer_size = (descriptor.mac_flags1 & IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_MASK) >>
                            IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_SHIFT;
    if (length < body_offset + 12u + trailer_size) return -EBADMSG;
    const uint8_t *body = frame + body_offset;
    const uint8_t *ies = body + 12;
    uint32_t ie_size = length - body_offset - 12 - trailer_size;
    if (ie_size > IWL9000_BSS_IE_MAX) return -EMSGSIZE;
    const uint8_t *ssid = NULL;
    uint8_t ssid_size = 0;
    for (uint32_t offset = 0; offset < ie_size;) {
        if (ie_size - offset < 2u || ies[offset + 1] > ie_size - offset - 2u) return -EBADMSG;
        const uint8_t *ie = ies + offset;
        if (ie[0] == 0) {
            if (ssid || ie[1] > IEEE80211_MAX_SSID_LEN) return -EBADMSG;
            ssid = ie + 2;
            ssid_size = ie[1];
        }
        if (ie[0] == 3 && (ie[1] != 1 || ie[2] != channel->number)) return -EBADMSG;
        if (ie[0] == 61 && (ie[1] != 22 || ie[2] != channel->number)) return -EBADMSG;
        offset += 2u + ie[1];
    }
    if (!ssid) return -EBADMSG;
    uint16_t interval;
    __builtin_memcpy(&interval, body + 8, sizeof(interval));
    if (!interval) return -EBADMSG;
    out->bss.network.frequency = channel->frequency;
    __builtin_memcpy(out->bss.network.bssid, frame + 16, 6);
    out->bss.network.ssid_len = ssid_size;
    __builtin_memcpy(out->bss.network.ssid, ssid, ssid_size);
    out->bss.signal_mbm = -(int32_t)energy * 100;
    out->bss.beacon_interval = interval;
    __builtin_memcpy(&out->bss.capability, body + 10, sizeof(out->bss.capability));
    __builtin_memcpy(&out->tsf, body, sizeof(out->tsf));
    out->system_time = descriptor.v1.gp2_on_air_rise;
    out->probe_response = frame[0] == IEEE80211_STYPE_PROBE_RESP;
    out->ie_size = (uint16_t)ie_size;
    __builtin_memcpy(out->ies, ies, ie_size);
    return 1;
}
