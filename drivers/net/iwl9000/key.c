/* SPDX-License-Identifier: Apache-2.0 */
#include "key.h"
#include "transport_internal.h"

_Static_assert(sizeof(struct iwm_add_sta_key_cmd_v1) == 64, "ADD_STA_KEY v1 layout");
_Static_assert(sizeof(struct iwm_add_sta_key_cmd) == 76, "ADD_STA_KEY v2 layout");

/** @copydoc iwl9000_key_erase */
void iwl9000_key_erase(void *storage, uint32_t size)
{
    volatile uint8_t *bytes = storage;
    for (uint32_t i = 0; i < size; ++i) bytes[i] = 0;
}

/** @brief Decode Linux's least-significant-byte-first six-byte sequence.
 * @param sequence Six readable bytes. @return Host-order 48-bit counter.
 */
static uint64_t key_sequence(const uint8_t sequence[6])
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 6; ++i) value |= (uint64_t)sequence[i] << (i * 8);
    return value;
}

/** @brief Send an API-46 key command and validate its exact status response.
 * @param context Exclusive AP context. @param request Checked key operation.
 * @param transmit_pn Preserved TX counter for identical-key reinstall, otherwise zero.
 * @return Zero or command/version/status errno.
 * All local command material is erased, including failure paths.
 */
static int key_command(struct iwl9000_context *context,
                         const struct net_wlan_key_request *request,
                         uint64_t transmit_pn)
{
    uint8_t version = iwl9000_firmware_key_version(context->firmware);
    if (!version) return -EOPNOTSUPP;
    union {
        struct iwm_add_sta_key_cmd_v1 v1;
        struct iwm_add_sta_key_cmd v2;
    } command = {0};
    struct iwm_add_sta_key_common *common = &command.v2.common;
    common->sta_id = IWL9000_AP_STA_ID;
    common->key_offset = request->pairwise ? 0 : request->index + 1;
    common->key_flags = IWM_STA_KEY_FLG_WEP_KEY_MAP |
                        (uint16_t)request->index << IWM_STA_KEY_FLG_KEYID_POS;
    if (!request->pairwise) common->key_flags |= IWM_STA_KEY_MULTICAST;
    if (context->peer.mfp) common->key_flags |= IWM_STA_KEY_MFP;
    if (request->operation == NET_WLAN_KEY_REMOVE) {
        common->key_flags |= IWM_STA_KEY_NOT_VALID;
    } else {
        common->key_flags |= IWM_STA_KEY_FLG_CCM;
        __builtin_memcpy(common->key, request->key, 16);
        /* Firmware v1/v2 leave bytes 2 and 3 of the CCMP replay field empty. */
        common->rx_secur_seq_cnt[0] = request->sequence[0];
        common->rx_secur_seq_cnt[1] = request->sequence[1];
        __builtin_memcpy(common->rx_secur_seq_cnt + 4, request->sequence + 2, 4);
        if (version == 2) command.v2.transmit_seq_cnt = transmit_pn;
    }
    uint32_t response = 0, received = 0;
    uint32_t size = version == 1 ? sizeof(command.v1) : sizeof(command.v2);
    int rc = iwl9000_transport_command(context->transport, IWM_ADD_STA_KEY, IWM_LONG_GROUP,
        version,
        &command, size, &response, sizeof(response), &received);
    iwl9000_key_erase(&command, sizeof(command));
    if (rc == -EMSGSIZE || (!rc && received != sizeof(response)))
        return iwl9000_transport_fail(context->transport, -EBADMSG);
    if (!rc && response != IWM_ADD_STA_SUCCESS)
        return iwl9000_transport_fail(context->transport, -EIO);
    return rc;
}

/** @copydoc iwl9000_key_validate */
int iwl9000_key_validate(const struct net_wlan_key_request *request)
{
    if (!request || request->index > 5 ||
        request->pairwise > 1 || (request->pairwise && request->index) ||
        (request->sequence_length && request->sequence_length != 6)) return -EINVAL;
    if (request->mode) return -EOPNOTSUPP;
    if (request->operation == NET_WLAN_KEY_INSTALL) {
        if (request->key_length != 16) return -EINVAL;
        uint32_t cipher = request->index >= 4 ? IWL9000_CIPHER_AES_CMAC : IWL9000_CIPHER_CCMP;
        return request->cipher == cipher ? 0 : -EOPNOTSUPP;
    }
    if (request->operation == NET_WLAN_KEY_REMOVE) return 0;
    if (request->operation != (request->index >= 4 ? NET_WLAN_KEY_DEFAULT_MGMT : NET_WLAN_KEY_DEFAULT))
        return -EOPNOTSUPP;
    return 0;
}

/** @brief Update one software BIP key while retaining IPN through identical reinstalls.
 * @param key Worker-owned IGTK slot. @param request Checked group key operation.
 * @return Zero or ENOENT for removal/default selection of an absent key.
 */
static int key_management(struct iwl9000_key *key, const struct net_wlan_key_request *request)
{
    if (request->operation == NET_WLAN_KEY_DEFAULT_MGMT)
        return key->installed ? 0 : -ENOENT;
    if (request->operation == NET_WLAN_KEY_REMOVE) {
        if (!key->installed) return -ENOENT;
        key->installed = false;
        return 0;
    }
    uint64_t sequence = key_sequence(request->sequence);
    bool identical = key->known && !__builtin_memcmp(key->bytes, request->key, 16);
    if (!identical) {
        iwl9000_key_erase(key, sizeof(*key));
        __builtin_memcpy(key->bytes, request->key, 16);
        key->known = true;
    }
    if (sequence > key->receive_pn[0]) key->receive_pn[0] = sequence;
    key->installed = true;
    return 0;
}

/** @copydoc iwl9000_key_update */
int iwl9000_key_update(struct iwl9000_keys *keys, struct iwl9000_context *context,
                         const struct net_wlan_key_request *request)
{
    if (!keys || !context) return -EINVAL;
    int validation = iwl9000_key_validate(request);
    if (validation) return validation;
    if (!context->associated) return -ENOTCONN;
    if (request->index >= 4) {
        if (!context->peer.mfp) return -EOPNOTSUPP;
        return key_management(&keys->management[request->index - 4], request);
    }
    unsigned slot = request->pairwise ? IWL9000_KEY_PAIRWISE_SLOT : request->index;
    struct iwl9000_key *key = &keys->slots[slot];
    if (request->operation == NET_WLAN_KEY_DEFAULT)
        return key->installed ? 0 : -ENOENT;
    if (request->operation == NET_WLAN_KEY_REMOVE) {
        if (!key->installed) return -ENOENT;
        key->installed = false;
        int rc = key_command(context, request, 0);
        if (rc && !iwl9000_transport_error(context->transport)) key->installed = true;
        if (!rc) key->installed = false;
        return rc;
    }
    bool identical = key->known && !__builtin_memcmp(key->bytes, request->key, 16);
    uint64_t sequence = key_sequence(request->sequence);
    if (identical && key->installed) {
        for (unsigned tid = 0; tid < IWL9000_KEY_RX_QUEUES; ++tid)
            if (sequence > key->receive_pn[tid]) key->receive_pn[tid] = sequence;
        return 0;
    }
    bool was_installed = key->installed;
    key->installed = false;
    int rc = key_command(context, request, identical ? key->transmit_pn : 0);
    if (rc) {
        if (!iwl9000_transport_error(context->transport)) key->installed = was_installed;
        return rc;
    }
    if (!identical) {
        iwl9000_key_erase(key, sizeof(*key));
        __builtin_memcpy(key->bytes, request->key, 16);
        key->known = true;
    }
    for (unsigned tid = 0; tid < IWL9000_KEY_RX_QUEUES; ++tid)
        if (!identical || sequence > key->receive_pn[tid]) key->receive_pn[tid] = sequence;
    key->installed = true;
    return 0;
}

/** @copydoc iwl9000_ccmp_encapsulate */
int iwl9000_ccmp_encapsulate(struct iwl9000_key *key, void *frame_data,
                              uint16_t *size, uint32_t capacity)
{
    if (!key || !frame_data || !size || *size < 24) return -EINVAL;
    if (!key->installed) return -ENOKEY;
    uint8_t *frame = frame_data;
    if ((frame[1] & 0x40u) || (frame[4] & 1u) ||
        (frame[0] & 0x0cu) == 4 || (frame[0] & 0x0cu) == 12 ||
        ((frame[0] & 0x0cu) == 8 && ((frame[0] & 0x80u) || (frame[1] & 3u) == 3)))
        return -EOPNOTSUPP;
    if ((uint32_t)*size + IWL9000_CCMP_HEADER_SIZE > capacity ||
        (uint32_t)*size + IWL9000_CCMP_HEADER_SIZE > IWL9000_TX_FRAME_MAX)
        return -EMSGSIZE;
    if (key->transmit_pn >= IWL9000_CCMP_PN_MAX) return -EOVERFLOW;
    uint64_t pn = ++key->transmit_pn;
    __builtin_memmove(frame + 24 + IWL9000_CCMP_HEADER_SIZE, frame + 24, *size - 24);
    frame[1] |= 0x40u;
    uint8_t *iv = frame + 24;
    iv[0] = (uint8_t)pn;
    iv[1] = (uint8_t)(pn >> 8);
    iv[2] = 0;
    iv[3] = 0x20;
    for (unsigned i = 2; i < 6; ++i) iv[i + 2] = (uint8_t)(pn >> (i * 8));
    *size += IWL9000_CCMP_HEADER_SIZE;
    return 0;
}
