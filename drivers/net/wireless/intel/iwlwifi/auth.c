/* SPDX-License-Identifier: Apache-2.0 */
#include "auth.h"
#include "protocol.h"
#include <linux/errno.h>

/** @copydoc iwl9000_auth_validate */
int iwl9000_auth_validate(const uint8_t mac[6], const struct iwl9000_peer *peer,
                            const uint8_t *frame, uint32_t size, bool receive)
{
    if (!mac || !peer || !frame || size < 30 || size > IEEE80211_MAX_DATA_LEN) return -EINVAL;
    if (frame[0] != 0xb0 || (frame[1] & 0xc7u) || (frame[22] & 15u) ||
        frame[24] != 3 || frame[25] || frame[27] ||
        (frame[26] != 1 && frame[26] != 2)) return -EBADMSG;
    const uint8_t *bssid = peer->bss.network.bssid;
    if (__builtin_memcmp(frame + 4, receive ? mac : bssid, 6) ||
        __builtin_memcmp(frame + 10, receive ? bssid : mac, 6) ||
        __builtin_memcmp(frame + 16, bssid, 6)) return -EACCES;
    return 0;
}

/** @copydoc iwl9000_auth_receive */
int iwl9000_auth_receive(const uint8_t mac[6], const struct iwl9000_peer *peer,
                           const struct iwl9000_notification *event, uint8_t *output,
                           uint32_t capacity, uint32_t *size)
{
    if (size) *size = 0;
    if (!mac || !peer || !event || !output || !size || (!event->data && event->size))
        return -EINVAL;
    if (event->group || event->opcode != IWM_REPLY_RX_MPDU_CMD) return 0;
    if (event->size < sizeof(struct iwm_rx_mpdu_desc)) return -EBADMSG;
    struct iwm_rx_mpdu_desc descriptor;
    __builtin_memcpy(&descriptor, event->data, sizeof(descriptor));
    const uint32_t valid = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK;
    if ((descriptor.status & valid) != valid) return 0;
    if (descriptor.mpdu_len > event->size - sizeof(descriptor) || descriptor.mpdu_len < 24)
        return -EBADMSG;
    const uint8_t *frame = event->data + sizeof(descriptor);
    if (frame[0] != 0xb0) return 0;
    unsigned channel = peer->bss.network.frequency == 2484 ? 14 :
        peer->bss.network.frequency < 2500 ? (peer->bss.network.frequency - 2407) / 5 :
        (peer->bss.network.frequency - 5000) / 5;
    if (descriptor.v1.channel != channel) return 0;
    if ((descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_AMSDU) ||
        (descriptor.status & IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK)) return -EBADMSG;
    unsigned pad = descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_PAD ? 2 : 0;
    unsigned trailer = (descriptor.mac_flags1 & IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_MASK) >>
                        IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_SHIFT;
    if (descriptor.mpdu_len < 30 + pad + trailer) return -EBADMSG;
    unsigned length = descriptor.mpdu_len - pad - trailer;
    if (length > capacity || length > IEEE80211_MAX_DATA_LEN) return -EMSGSIZE;
    uint8_t prefix[30];
    __builtin_memcpy(prefix, frame, 24);
    __builtin_memcpy(prefix + 24, frame + 24 + pad, 6);
    int rc = iwl9000_auth_validate(mac, peer, prefix, sizeof(prefix), true);
    if (rc) return rc;
    __builtin_memcpy(output, frame, 24);
    __builtin_memcpy(output + 24, frame + 24 + pad, length - 24);
    *size = length;
    return 1;
}
