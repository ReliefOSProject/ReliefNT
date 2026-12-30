/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/string.h>
#include "pmf.h"
#include "cmac.h"
#include "protocol.h"
#include <reliefnt/random.h>
#include <linux/errno.h>

/** @brief Decode a bounded little-endian management scalar.
 * @param bytes Two readable bytes. @return Host-order scalar.
 */
static uint16_t pmf_le16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)bytes[1] << 8;
}

/** @brief Decode a six-byte BIP sequence in Linux/802.11 wire order.
 * @param bytes Six readable bytes. @return Host-order IPN.
 */
static uint64_t pmf_ipn(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 6; ++i) value |= (uint64_t)bytes[i] << (i * 8);
    return value;
}

/** @brief Check the final MMIE and authenticate a group robust management body.
 * @param keys Association IGTK slots. @param frame Checked 24-byte MAC header.
 * @param body Unpadded body including MMIE. @param size Exact body bytes.
 * @param out_pn Required candidate IPN. @param out_key Required selected key.
 * @return Zero or a drop errno. Replay state remains unchanged until MLME accepts.
 */
static int pmf_bip(struct iwl9000_keys *keys, const uint8_t *frame,
                     const uint8_t *body, uint32_t size,
                     uint64_t *out_pn, struct iwl9000_key **out_key)
{
    if (size < 20 || (frame[1] & 0x40u)) return -EBADMSG;
    const uint8_t *mmie = body + size - 18;
    if (mmie[0] != 76 || mmie[1] != 16) return -EBADMSG;
    uint16_t index = pmf_le16(mmie + 2);
    if (index < 4 || index > 5) return -EACCES;
    struct iwl9000_key *key = &keys->management[index - 4];
    uint64_t pn = pmf_ipn(mmie + 4);
    if (!key->installed || pn <= key->receive_pn[0]) return -EACCES;
    uint8_t aad[20] = {frame[0], frame[1] & (uint8_t)~0x38u};
    __builtin_memcpy(aad + 2, frame + 4, 18);
    const uint8_t zeros[8] = {0};
    const struct iwl9000_cmac_segment segments[] = {
        {aad, sizeof(aad)}, {body, size - 8}, {zeros, sizeof(zeros)},
    };
    uint8_t mic[16];
    int rc = iwl9000_aes_cmac(key->bytes, segments, 3, mic);
    uint8_t difference = 0;
    if (!rc)
        for (unsigned i = 0; i < 8; ++i) difference |= mic[i] ^ mmie[10 + i];
    memzero_explicit(mic, sizeof(mic));
    if (rc || difference) return -EACCES;
    *out_key = key;
    *out_pn = pn;
    return 0;
}

/** @copydoc iwl9000_pmf_receive */
int iwl9000_pmf_receive(struct iwl9000_pmf *pmf, struct iwl9000_keys *keys,
                          const uint8_t mac[6], const struct iwl9000_peer *peer,
                          const struct iwl9000_notification *event,
                          struct iwl9000_mlme_response *out)
{
    if (out) __builtin_memset(out, 0, sizeof(*out));
    if (!pmf || !keys || !mac || !peer || !peer->mfp || !event || !out ||
        (!event->data && event->size)) return -EINVAL;
    if (event->group || event->opcode != IWM_REPLY_RX_MPDU_CMD) return 0;
    if (event->size < sizeof(struct iwm_rx_mpdu_desc)) return -EBADMSG;
    struct iwm_rx_mpdu_desc descriptor;
    __builtin_memcpy(&descriptor, event->data, sizeof(descriptor));
    const uint32_t valid = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK;
    if ((descriptor.status & valid) != valid) return 0;
    if (descriptor.mpdu_len < 24 || descriptor.mpdu_len > event->size - sizeof(descriptor))
        return -EBADMSG;
    const uint8_t *frame = event->data + sizeof(descriptor);
    if (frame[0] != 0xc0 && frame[0] != 0xa0 && frame[0] != 0xd0) return 0;
    static const uint8_t broadcast[6] = {255,255,255,255,255,255};
    bool group = frame[4] & 1u;
    if (__builtin_memcmp(frame + 10, peer->bss.network.bssid, 6) ||
        __builtin_memcmp(frame + 16, peer->bss.network.bssid, 6) ||
        __builtin_memcmp(frame + 4, group ? broadcast : mac, 6)) return 0;
    uint32_t channel = peer->bss.network.frequency == 2484 ? 14 :
                       peer->bss.network.frequency < 2500 ? (peer->bss.network.frequency - 2407) / 5 :
                       (peer->bss.network.frequency - 5000) / 5;
    if (descriptor.v1.channel != channel) return 0;
    if ((frame[1] & 0x87u) || (frame[22] & 15u) ||
        (descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_AMSDU)) return -EBADMSG;
    unsigned offset = 24;
    uint64_t pn = 0;
    struct iwl9000_key *key = NULL;
    if (!group && (frame[1] & 0x40u)) {
        uint32_t verified = IWM_RX_MPDU_RES_STATUS_DEC_DONE | IWM_RX_MPDU_RES_STATUS_MIC_OK;
        if ((descriptor.status & IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK) !=
            IWM_RX_MPDU_RES_STATUS_SEC_CCM_ENC || (descriptor.status & verified) != verified)
            return -EACCES;
        if (descriptor.mpdu_len < offset + 8) return -EBADMSG;
        const uint8_t *iv = frame + offset;
        if (iv[2] || iv[3] != 0x20) return -EBADMSG;
        key = &keys->slots[IWL9000_KEY_PAIRWISE_SLOT];
        pn = (uint64_t)iv[0] | (uint64_t)iv[1] << 8;
        for (unsigned i = 2; i < 6; ++i) pn |= (uint64_t)iv[i + 2] << (i * 8);
        if (!key->installed || pn <= key->receive_pn[17]) return -EACCES;
        offset += 8;
    } else if (!group && (descriptor.status & IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK))
        return -EACCES;
    if (descriptor.mac_flags2 & IWM_RX_MPDU_MFLG2_PAD) offset += 2;
    unsigned trailer = (descriptor.mac_flags1 & IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_MASK) >>
                        IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_SHIFT;
    if (descriptor.mpdu_len < offset + trailer) return -EBADMSG;
    unsigned size = descriptor.mpdu_len - offset - trailer;
    const uint8_t *body = frame + offset;
    if (group) {
        int rc = pmf_bip(keys, frame, body, size, &pn, &key);
        if (rc) return rc;
        size -= 18;
    } else if (!key) {
        if ((frame[0] == 0xc0 || frame[0] == 0xa0) && size == 2 &&
            (pmf_le16(body) == 6 || pmf_le16(body) == 7)) pmf->requested = true;
        return -EACCES;
    }
    if (frame[0] == 0xd0) {
        if (group || size != 4 || body[0] != 8 || body[1] > 1) return -EOPNOTSUPP;
        uint16_t transaction = pmf_le16(body + 2);
        if (!body[1]) {
            pmf->response = transaction;
            pmf->response_pending = true;
        } else if (pmf->active) {
            for (unsigned i = 0; i < pmf->count; ++i) {
                if (transaction != pmf->transactions[i]) continue;
                pmf->active = pmf->requested = false;
                pmf->count = 0;
                break;
            }
        }
        key->receive_pn[17] = pn;
        return 0;
    }
    if (size != 2 || !pmf_le16(body)) return -EBADMSG;
    descriptor.mpdu_len = 24 + size;
    descriptor.mac_flags1 &= (uint8_t)~IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_MASK;
    descriptor.mac_flags2 &= (uint8_t)~IWM_RX_MPDU_MFLG2_PAD;
    descriptor.status &= ~IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK;
    uint8_t normalized_bytes[sizeof(descriptor) + 26];
    __builtin_memcpy(normalized_bytes, &descriptor, sizeof(descriptor));
    uint8_t *plain = normalized_bytes + sizeof(descriptor);
    __builtin_memcpy(plain, frame, 24);
    plain[1] &= (uint8_t)~0x40u;
    __builtin_memcpy(plain + 24, body, size);
    struct iwl9000_notification normalized = *event;
    normalized.data = normalized_bytes;
    normalized.size = sizeof(descriptor) + descriptor.mpdu_len;
    int rc = iwl9000_mlme_receive(mac, peer, &normalized, out);
    if (rc == 1) key->receive_pn[group ? 0 : 17] = pn;
    return rc;
}

/** @brief Build and queue one protected SA Query action using a fresh CCMP PN.
 * @param keys Association PTK. @param context Checked associated firmware context.
 * @param action Zero for request, one for response. @param transaction Opaque ID.
 * @return Zero or frame/transport errno, including retryable EAGAIN.
 */
static int pmf_send(struct iwl9000_keys *keys, struct iwl9000_context *context,
                      uint8_t action, uint16_t transaction)
{
    uint8_t frame[36] = {0xd0};
    const uint8_t *bssid = context->peer.bss.network.bssid;
    __builtin_memcpy(frame + 4, bssid, 6);
    __builtin_memcpy(frame + 10, context->nvm->mac, 6);
    __builtin_memcpy(frame + 16, bssid, 6);
    frame[24] = 8;
    frame[25] = action;
    frame[26] = (uint8_t)transaction;
    frame[27] = (uint8_t)(transaction >> 8);
    uint16_t size = 28;
    struct iwl9000_key *key = &keys->slots[IWL9000_KEY_PAIRWISE_SLOT];
    int rc = iwl9000_ccmp_encapsulate(key, frame, &size, sizeof(frame));
    return rc ? rc : iwl9000_transport_transmit_ccmp(context->transport, context->queue,
                                                      frame, size, key->bytes);
}

/** @copydoc iwl9000_pmf_service */
int iwl9000_pmf_service(struct iwl9000_pmf *pmf, struct iwl9000_keys *keys,
                          struct iwl9000_context *context, uint64_t now_us,
                          bool tx_allowed)
{
    if (!pmf || !keys || !context || !context->associated || !context->peer.mfp)
        return -EINVAL;
    if (pmf->requested && !pmf->active) {
        pmf->active = true;
        pmf->requested = false;
        pmf->count = 0;
        pmf->started_us = pmf->next_us = now_us;
    }
    if (pmf->active && now_us - pmf->started_us >= IWL9000_SA_QUERY_TIMEOUT_US)
        return -ETIMEDOUT;
    if (!tx_allowed) return 0;
    if (pmf->response_pending) {
        int rc = pmf_send(keys, context, 1, pmf->response);
        if (rc) return rc == -EAGAIN ? 0 : rc;
        pmf->response_pending = false;
    }
    if (!pmf->active) return 0;
    if (now_us < pmf->next_us || pmf->count == IWL9000_SA_QUERY_IDS || !kernel_random_ready()) return 0;
    uint16_t transaction;
    int rc = kernel_random_fill(&transaction, sizeof(transaction));
    if (!rc) rc = pmf_send(keys, context, 0, transaction);
    if (rc) return rc == -EAGAIN ? 0 : rc;
    pmf->transactions[pmf->count++] = transaction;
    pmf->next_us = now_us + IWL9000_SA_QUERY_RETRY_US;
    return 0;
}
