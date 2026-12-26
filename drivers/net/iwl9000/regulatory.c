/* SPDX-License-Identifier: BSD-3-Clause */
/* MCC ABI and extended-NVM geographic channel ordering follow the BSD option
 * of Intel iwlwifi in Linux v6.12 and OpenBSD iwm. See LICENSE.iwm.
 */
#include "regulatory.h"
#include "transport_internal.h"

/** @brief Validate an applied ISO-style alpha2 or the world domain.
 * @param first First ASCII byte. @param second Second ASCII byte.
 * @return True for an uppercase pair or ASCII 00, excluding the ZZ request.
 */
static bool country_valid(uint8_t first, uint8_t second)
{
    if (first == '0' && second == '0') return true;
    return first >= 'A' && first <= 'Z' && second >= 'A' && second <= 'Z' &&
           !(first == 'Z' && second == 'Z');
}

/** @brief Check a represented firmware MCC origin or current-profile query.
 * @param source Firmware source byte. @return True for a defined usable value.
 */
static bool source_valid(uint8_t source)
{
    return source != IWM_MCC_SOURCE_RESERVED && (source <= IWM_MCC_SOURCE_MCC_API ||
        source == IWM_MCC_SOURCE_GET_CURRENT || source == IWM_MCC_SOURCE_GETTING_MCC_TEST_MODE);
}

/** @copydoc iwl9000_regulatory_parse */
int iwl9000_regulatory_parse(const struct iwl9000_nvm *nvm, const void *data,
                               uint32_t size, uint8_t version,
                               struct iwl9000_regulatory *out)
{
    if (out) __builtin_memset(out, 0, sizeof(*out));
    if (!nvm || !data || !out) return -EINVAL;
    if (version < 1 || version > 3) return -EOPNOTSUPP;
    const uint8_t *bytes = data;
    uint32_t header = version == 1 ? sizeof(struct iwm_mcc_update_resp_v1) :
                                      sizeof(struct iwm_mcc_update_resp_v3);
    if (size < header) return -EBADMSG;
    uint32_t count = iwl9000_get_le32(bytes + header - 4);
    if (!count || count > IWL9000_NVM_CHANNELS || size != header + count * 4) return -EBADMSG;
    uint32_t status = iwl9000_get_le32(bytes);
    if (status == IWM_MCC_RESP_LOW_PRIORITY) return -EAGAIN;
    if (status == IWM_MCC_RESP_NVM_DISABLED) return -EOPNOTSUPP;
    if (status != IWM_MCC_RESP_NEW_CHAN_PROFILE && status != IWM_MCC_RESP_SAME_CHAN_PROFILE)
        return status <= IWM_MCC_RESP_TEST_MODE_DENIAL_OF_SERVICE ? -EACCES : -EBADMSG;
    uint8_t first = bytes[5], second = bytes[4];
    if (!first && !second) first = second = '0';
    uint8_t source = bytes[7];
    if (!country_valid(first, second) || !source_valid(source))
        return -EBADMSG;
    struct iwl9000_regulatory result = {
        .alpha2 = {first, second}, .source = source, .capability = bytes[6], .ready = true,
    };
    if (version == 3) __builtin_memcpy(&result.geo_info, bytes + 10, sizeof(result.geo_info));
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        struct iwl9000_nvm_channel *channel = &result.channels[i];
        channel->number = nvm->channels[i].number;
        channel->frequency = nvm->channels[i].frequency;
        if (i >= count) continue;
        channel->flags = (uint16_t)iwl9000_get_le32(bytes + header + i * 4);
        uint32_t band = i < 14 ? IWM_NVM_SKU_CAP_BAND_24GHZ : IWM_NVM_SKU_CAP_BAND_52GHZ;
        channel->enabled = (nvm->sku & band) && (channel->flags & IWM_NVM_CHANNEL_VALID);
    }
    *out = result;
    return 0;
}

/** @copydoc iwl9000_regulatory_update */
int iwl9000_regulatory_update(struct iwl9000_transport *transport,
                                const struct iwl9000_firmware *firmware, const struct iwl9000_nvm *nvm,
                                uint16_t mcc, uint8_t source, struct iwl9000_regulatory *out)
{
    if (out) __builtin_memset(out, 0, sizeof(*out));
    if (!transport || !firmware || !nvm || !out || transport->image_type != IWL9000_IMAGE_RUNTIME)
        return -EINVAL;
    bool query = mcc == (('Z' << 8) | 'Z');
    if ((!query && !country_valid((uint8_t)(mcc >> 8), (uint8_t)mcc)) || !source_valid(source))
        return -EINVAL;
    if (!transport->commands_ready || transport->state != IWL9000_TRANSPORT_ALIVE) return -ENETDOWN;
    int rc = iwl9000_transport_error(transport);
    if (rc) return rc;
    if (!nvm->lar_enabled) {
        if (!query) return -EOPNOTSUPP;
        __builtin_memcpy(out->channels, nvm->channels, sizeof(out->channels));
        out->alpha2[0] = out->alpha2[1] = '0';
        out->ready = true;
        return 0;
    }
    if (!iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_LAR_SUPPORT))
        return -EOPNOTSUPP;
    uint8_t fallback = iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_LAR_SUPPORT_V3) ? 3 : 1;
    uint8_t version = iwl9000_firmware_command_version(firmware, IWM_LONG_GROUP,
                                                        IWM_MCC_UPDATE_CMD, true, fallback);
    if (version < 1 || version > 3) return -EOPNOTSUPP;
    const struct iwm_mcc_update_cmd command = {
        .mcc = mcc, .source_id = source,
    };
    uint8_t response[sizeof(struct iwm_mcc_update_resp_v3) + IWL9000_NVM_CHANNELS * 4];
    uint32_t length = 0;
    uint32_t command_size = version == 1 ? sizeof(struct iwm_mcc_update_cmd_v1) : sizeof(command);
    rc = iwl9000_transport_command(transport, IWM_MCC_UPDATE_CMD, 0, 0, &command, command_size,
                                      response, sizeof(response), &length);
    if (rc) return rc;
    return iwl9000_regulatory_parse(nvm, response, length, version, out);
}

/** @copydoc iwl9000_regulatory_load */
int iwl9000_regulatory_load(struct iwl9000_transport *transport,
                              const struct iwl9000_firmware *firmware,
                              const struct iwl9000_nvm *nvm, struct iwl9000_regulatory *out)
{
    bool multisource = iwl9000_firmware_api(firmware, IWM_UCODE_TLV_API_WIFI_MCC_UPDATE) ||
                       iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_LAR_MULTI_MCC);
    return iwl9000_regulatory_update(transport, firmware, nvm, ('Z' << 8) | 'Z',
                                       multisource ? IWM_MCC_SOURCE_GET_CURRENT : IWM_MCC_SOURCE_OLD_FW, out);
}
