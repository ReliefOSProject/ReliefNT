/* SPDX-License-Identifier: Apache-2.0 */
#include "data.h"
#include "protocol.h"
#include "key.h"
#include <linux/errno.h>

#define IWL9000_IEEE80211_MSDU_MAX 2304u
#define IWL9000_ETHERNET_HEADER_SIZE 14u
#define IWL9000_LLC_SNAP_SIZE 8u
#define IWL9000_80211_DATA_FC 0x0008u
#define IWL9000_80211_TO_DS 0x0100u
#define IWL9000_80211_FROM_DS 0x0200u
#define IWL9000_80211_MORE_FRAG 0x0400u
#define IWL9000_80211_PROTECTED 0x4000u
#define IWL9000_80211_ORDER 0x8000u
#define IWL9000_80211_QOS 0x0080u
#define IWL9000_80211_NULL_DATA 0x0040u
#define IWL9000_ETHERNET_TYPE_MIN 0x0600u
#define IWL9000_ETHERTYPE_AARP 0x80f3u
#define IWL9000_ETHERTYPE_IPX 0x8137u

/** @brief Check that an Ethernet destination contains at least one set bit.
 * @param address Six-byte address. @return True unless it is all zero.
 */
static bool data_nonzero_address(const uint8_t address[6])
{
    uint8_t nonzero = 0;
    for (unsigned i = 0; i < 6; ++i) nonzero |= address[i];
    return nonzero != 0;
}

/** @brief Validate a nonzero unicast address used as a station or BSSID.
 * @param address Six-byte IEEE 802 address. @return True when usable.
 */
static bool data_unicast_address(const uint8_t address[6])
{
    return !(address[0] & 1u) && data_nonzero_address(address);
}

/** @brief Read one little-endian 802.11 field without alignment assumptions.
 * @param bytes Two readable bytes. @return Host-order value.
 */
static uint16_t data_get_le16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)bytes[1] << 8;
}

/** @copydoc iwl9000_ethernet_encapsulate */
int iwl9000_ethernet_encapsulate(const uint8_t station_mac[6], const uint8_t bssid[6],
                                 const void *ethernet_data, uint32_t ethernet_size,
                                 void *out_mpdu, uint32_t capacity, uint16_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!station_mac || !bssid || !ethernet_data || !out_mpdu || !out_size ||
        !data_unicast_address(station_mac) || !data_unicast_address(bssid) ||
        ethernet_size < IWL9000_ETHERNET_HEADER_SIZE)
        return -EINVAL;
    if (ethernet_size > IWL9000_IEEE80211_MSDU_MAX + IWL9000_ETHERNET_HEADER_SIZE)
        return -EMSGSIZE;
    const uint8_t *ethernet = ethernet_data;
    if (!data_nonzero_address(ethernet) || __builtin_memcmp(ethernet + 6, station_mac, 6))
        return -EINVAL;
    uint16_t protocol = (uint16_t)ethernet[12] << 8 | ethernet[13];
    uint32_t payload_size = ethernet_size - IWL9000_ETHERNET_HEADER_SIZE;
    uint32_t snap_size = 0;
    if (protocol >= IWL9000_ETHERNET_TYPE_MIN) {
        snap_size = IWL9000_LLC_SNAP_SIZE;
    } else {
        if (protocol > 1500u) return -EINVAL;
        if (protocol > payload_size) return -EBADMSG;
        payload_size = protocol;
    }
    uint32_t msdu_size = payload_size + snap_size;
    uint32_t mpdu_size = sizeof(struct ieee80211_frame) + msdu_size;
    if (msdu_size > IWL9000_IEEE80211_MSDU_MAX || mpdu_size > IWL9000_TX_FRAME_MAX ||
        mpdu_size > capacity)
        return -EMSGSIZE;

    uint8_t *frame = out_mpdu;
    __builtin_memset(frame, 0, sizeof(struct ieee80211_frame));
    frame[0] = (uint8_t)IWL9000_80211_DATA_FC;
    frame[1] = (uint8_t)((IWL9000_80211_DATA_FC | IWL9000_80211_TO_DS) >> 8);
    __builtin_memcpy(frame + 4, bssid, 6);
    __builtin_memcpy(frame + 10, station_mac, 6);
    __builtin_memcpy(frame + 16, ethernet, 6);
    uint8_t *body = frame + sizeof(struct ieee80211_frame);
    if (snap_size) {
        static const uint8_t snap_prefix[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
        __builtin_memcpy(body, snap_prefix, sizeof(snap_prefix));
        if (protocol == IWL9000_ETHERTYPE_AARP || protocol == IWL9000_ETHERTYPE_IPX)
            body[5] = 0xf8;
        __builtin_memcpy(body + sizeof(snap_prefix), ethernet + 12, 2);
    }
    __builtin_memcpy(body + snap_size, ethernet + IWL9000_ETHERNET_HEADER_SIZE, payload_size);
    *out_size = (uint16_t)mpdu_size;
    return 0;
}

/** @brief Decode checked data frames with optional CCMP key and replay state.
 * @param station_mac Station receive address. @param bssid Current AP.
 * @param event Borrowed MQ event. @param keys Optional current key state.
 * @param ethernet_data Output. @param capacity Writable bytes.
 * @param out_size Required length. @return One frame, zero filtered or negative errno.
 */
static int data_decapsulate(const uint8_t station_mac[6], const uint8_t bssid[6],
                              const struct iwl9000_notification *event,
                              struct iwl9000_keys *keys, void *ethernet_data,
                              uint32_t capacity, uint32_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!station_mac || !bssid || !event || !ethernet_data || !out_size ||
        !data_unicast_address(station_mac) || !data_unicast_address(bssid) ||
        (!event->data && event->size))
        return -EINVAL;
    if (event->group || event->opcode != IWM_REPLY_RX_MPDU_CMD) return 0;
    if (event->size < sizeof(struct iwm_rx_mpdu_desc)) return -EBADMSG;

    struct iwm_rx_mpdu_desc descriptor;
    __builtin_memcpy(&descriptor, event->data, sizeof(descriptor));
    const uint16_t valid_rx = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK;
    if ((descriptor.status & valid_rx) != valid_rx) return 0;
    if (descriptor.mpdu_len > event->size - sizeof(descriptor) ||
        descriptor.mpdu_len < sizeof(struct ieee80211_frame))
        return -EBADMSG;

    const uint8_t *frame = event->data + sizeof(descriptor);
    uint16_t frame_control = data_get_le16(frame);
    if ((frame_control & 3u) || (frame_control & 0x000cu) != IWL9000_80211_DATA_FC)
        return 0;
    if (frame_control & IWL9000_80211_NULL_DATA) return 0;
    uint16_t direction = frame_control & (IWL9000_80211_TO_DS | IWL9000_80211_FROM_DS);
    if (direction != IWL9000_80211_FROM_DS)
        return direction == (IWL9000_80211_TO_DS | IWL9000_80211_FROM_DS) ?
               -EOPNOTSUPP : 0;
    if (frame_control & IWL9000_80211_MORE_FRAG) return -EOPNOTSUPP;
    if (data_get_le16(frame + 22) & 0x000fu) return -EOPNOTSUPP;
    if (__builtin_memcmp(frame + 10, bssid, 6)) return 0;
    if (!data_nonzero_address(frame + 4)) return -EBADMSG;
    if (!(frame[4] & 1u) && __builtin_memcmp(frame + 4, station_mac, 6)) return 0;
    if (!data_unicast_address(frame + 16)) return -EBADMSG;

    uint32_t header_size = sizeof(struct ieee80211_frame);
    if (frame_control & IWL9000_80211_QOS) {
        header_size += 2;
        if (descriptor.mpdu_len < header_size) return -EBADMSG;
        const uint8_t *qos_control = frame + sizeof(struct ieee80211_frame);
        if (qos_control[0] & 0x80u) return -EOPNOTSUPP;
        if (frame_control & IWL9000_80211_ORDER) header_size += 4;
    }
    if (descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_AMSDU) return -EOPNOTSUPP;
    if (descriptor.mpdu_len < header_size) return -EBADMSG;
    uint32_t body_offset = header_size;
    uint64_t pn = 0, *receive_pn = NULL;
    if (frame_control & IWL9000_80211_PROTECTED) {
        const uint32_t verified = IWM_RX_MPDU_RES_STATUS_DEC_DONE | IWM_RX_MPDU_RES_STATUS_MIC_OK;
        if (!keys || (descriptor.status & IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK) !=
            IWM_RX_MPDU_RES_STATUS_SEC_CCM_ENC || (descriptor.status & verified) != verified)
            return -EACCES;
        body_offset += IWL9000_CCMP_HEADER_SIZE;
        if (descriptor.mpdu_len < body_offset) return -EBADMSG;
        const uint8_t *iv = frame + header_size;
        if (iv[2] || (iv[3] & 0x3fu) != 0x20u) return -EBADMSG;
        unsigned index = iv[3] >> 6;
        bool group = frame[4] & 1u;
        if (!group && index) return -EACCES;
        struct iwl9000_key *key = &keys->slots[group ? index : IWL9000_KEY_PAIRWISE_SLOT];
        if (!key->installed) return -EACCES;
        unsigned tid = frame_control & IWL9000_80211_QOS ? frame[24] & 0x0fu : 16u;
        receive_pn = &key->receive_pn[tid];
        pn = (uint64_t)iv[0] | (uint64_t)iv[1] << 8;
        for (unsigned i = 2; i < 6; ++i) pn |= (uint64_t)iv[i + 2] << (i * 8);
        if (pn <= *receive_pn) return -EACCES;
    } else if (descriptor.status & IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK) return -EACCES;
    if (descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_PAD) body_offset += 2;
    uint32_t trailer_size = (descriptor.mac_flags1 & IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_MASK) >>
                            IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_SHIFT;
    if (descriptor.mpdu_len < body_offset + trailer_size) return -EBADMSG;
    const uint8_t *body = frame + body_offset;
    uint32_t body_size = descriptor.mpdu_len - body_offset - trailer_size;
    if (body_size > IWL9000_IEEE80211_MSDU_MAX) return -EBADMSG;

    uint16_t field = (uint16_t)body_size;
    uint32_t payload_offset = 0;
    bool snap = body_size >= IWL9000_LLC_SNAP_SIZE && body[0] == 0xaa &&
                body[1] == 0xaa && body[2] == 0x03 && !body[3] && !body[4];
    if (snap) {
        uint16_t protocol = (uint16_t)body[6] << 8 | body[7];
        bool rfc1042 = !body[5] && protocol != IWL9000_ETHERTYPE_AARP &&
                       protocol != IWL9000_ETHERTYPE_IPX;
        if (protocol >= IWL9000_ETHERNET_TYPE_MIN && (rfc1042 || body[5] == 0xf8)) {
            field = protocol;
            payload_offset = IWL9000_LLC_SNAP_SIZE;
        }
    }
    uint32_t payload_size = body_size - payload_offset;
    if (!payload_offset && body_size > 1500u) return -EMSGSIZE;
    uint32_t frame_size = IWL9000_ETHERNET_HEADER_SIZE + payload_size;
    if (frame_size > capacity) return -EMSGSIZE;

    uint8_t *ethernet = ethernet_data;
    __builtin_memcpy(ethernet, frame + 4, 6);
    __builtin_memcpy(ethernet + 6, frame + 16, 6);
    ethernet[12] = (uint8_t)(field >> 8);
    ethernet[13] = (uint8_t)field;
    __builtin_memcpy(ethernet + IWL9000_ETHERNET_HEADER_SIZE, body + payload_offset, payload_size);
    *out_size = frame_size;
    if (receive_pn) *receive_pn = pn;
    return 1;
}

/** @copydoc iwl9000_mpdu_decapsulate */
int iwl9000_mpdu_decapsulate(const uint8_t station_mac[6], const uint8_t bssid[6],
                             const struct iwl9000_notification *event,
                             void *ethernet, uint32_t capacity, uint32_t *out_size)
{
    return data_decapsulate(station_mac, bssid, event, NULL, ethernet, capacity, out_size);
}

/** @copydoc iwl9000_mpdu_decapsulate_secure */
int iwl9000_mpdu_decapsulate_secure(const uint8_t station_mac[6], const uint8_t bssid[6],
                                    const struct iwl9000_notification *event,
                                    struct iwl9000_keys *keys, void *ethernet,
                                    uint32_t capacity, uint32_t *out_size)
{
    if (!keys) {
        if (out_size) *out_size = 0;
        return -EINVAL;
    }
    return data_decapsulate(station_mac, bssid, event, keys, ethernet, capacity, out_size);
}
