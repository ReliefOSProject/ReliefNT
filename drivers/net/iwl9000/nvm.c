/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Extended NVM definitions and field layout follow OpenBSD iwm and Intel's
 * BSD-licensed firmware API. See LICENSE.iwm for the redistribution notices.
 */
#include "nvm.h"
#include "transport_internal.h"
#include <linux/errno.h>

#define NVM_CHUNK 2048u
#define NVM_CSR_MAC_OTP 0x380u
#define NVM_CSR_MAC_STRAP 0x388u

_Static_assert(sizeof(struct iwm_nvm_access_cmd) == 8, "NVM request layout");
_Static_assert(sizeof(struct iwm_nvm_access_resp) == 8, "NVM response layout");
_Static_assert(IWL9000_NVM_SECTIONS == IWM_NVM_NUM_OF_SECTIONS, "NVM section count");

static const uint8_t channel_numbers[IWL9000_NVM_CHANNELS] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92,
    96, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165, 169, 173, 177, 181,
};

/** @brief Read an unaligned two-byte little-endian NVM field.
 * @param data Two checked readable bytes. @return Host-order field value.
 */
static uint16_t nvm_word(const uint8_t *data)
{
    uint16_t value;
    __builtin_memcpy(&value, data, sizeof(value));
    return value;
}

/** @copydoc iwl9000_nvm_read_section */
int iwl9000_nvm_read_section(struct iwl9000_transport *transport, uint16_t section,
                              void *data, uint32_t capacity, uint32_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!transport || !data || !out_size || capacity < IWL9000_NVM_SECTION_MAX ||
        section >= IWL9000_NVM_SECTIONS)
        return -EINVAL;
    __builtin_memset(data, 0, IWL9000_NVM_SECTION_MAX);
    uint32_t offset = 0;
    int rc = 0;
    while (offset < IWL9000_NVM_SECTION_MAX) {
        transport->nvm_trace.section = section;
        transport->nvm_trace.offset = (uint16_t)offset;
        transport->nvm_trace.response_size = 0;
        transport->nvm_trace.response_valid = false;
        transport->nvm_trace.parsing = false;
        iwl9000_trace(transport, "nvm-read", -EINPROGRESS);
        const struct iwm_nvm_access_cmd request = {
            .type = section, .offset = (uint16_t)offset, .length = NVM_CHUNK,
        };
        uint8_t *reply = transport->control_scratch;
        const uint32_t reply_capacity = sizeof(struct iwm_nvm_access_resp) + NVM_CHUNK;
        uint32_t reply_size = 0;
        rc = iwl9000_transport_command(transport, IWM_NVM_ACCESS_CMD, 0, 0,
                                       &request, sizeof(request), reply, reply_capacity, &reply_size);
        transport->nvm_trace.response_size = reply_size;
        if (rc) break;
        if (reply_size < sizeof(struct iwm_nvm_access_resp)) {
            rc = -EBADMSG;
            break;
        }
        struct iwm_nvm_access_resp response;
        __builtin_memcpy(&response, reply, sizeof(response));
        transport->nvm_trace.response_offset = response.offset;
        transport->nvm_trace.response_length = response.length;
        transport->nvm_trace.response_type = response.type;
        transport->nvm_trace.response_status = response.status;
        transport->nvm_trace.response_valid = true;
        if (response.offset != offset || response.type != section) {
            rc = -EBADMSG;
            break;
        }
        if (response.status) {
            /* Error replies have no data. API-46 can echo the requested
             * length here, so only successful replies define a data length. */
            if (reply_size != sizeof(response)) rc = -EBADMSG;
            else if (response.status == 1) rc = offset ? 0 : -ENOENT;
            else rc = -ENODATA;
            break;
        }
        if (response.length > NVM_CHUNK || response.length != reply_size - sizeof(response)) {
            rc = -EBADMSG;
            break;
        }
        __builtin_memcpy((uint8_t *)data + offset, reply + sizeof(response), response.length);
        offset += response.length;
        if (response.length < NVM_CHUNK) break;
    }
    if (!rc && !offset) rc = -ENOENT;
    if (rc) __builtin_memset(data, 0, IWL9000_NVM_SECTION_MAX);
    else *out_size = offset;
    iwl9000_trace(transport, "nvm-section", rc);
    return rc;
}

/** @brief Reject missing, zero, multicast and reserved firmware MAC addresses.
 * @param mac Nullable six-byte candidate. @return True for a usable identity.
 */
static bool mac_valid(const uint8_t *mac)
{
    static const uint8_t reserved[6] = {0x02, 0xcc, 0xaa, 0xff, 0xee, 0x00};
    static const uint8_t zero[6];
    return mac && !(mac[0] & 1u) && __builtin_memcmp(mac, zero, 6) &&
           __builtin_memcmp(mac, reserved, 6);
}

/** @brief Read an Intel 9000 CSR identity without waking the MAC processor.
 * @param transport Exclusive transport retaining its powered MMIO mapping.
 * @param offset First register of the STRAP or OTP CSR address pair.
 * @param mac Required six-byte output in network byte order.
 */
static void nvm_csr_address(struct iwl9000_transport *transport, uint32_t offset, uint8_t *mac)
{
    uint32_t first = iwl9000_read(transport, offset);
    uint32_t last = iwl9000_read(transport, offset + 4);
    mac[0] = first >> 24;
    mac[1] = first >> 16;
    mac[2] = first >> 8;
    mac[3] = first;
    mac[4] = last >> 8;
    mac[5] = last;
}

/** @copydoc iwl9000_nvm_parse */
int iwl9000_nvm_parse(const struct iwl9000_nvm_section *sections, uint32_t phy_config,
                       const uint8_t *hardware_mac, struct iwl9000_nvm *out)
{
    if (!out) return -EINVAL;
    *out = (struct iwl9000_nvm){0};
    if (!sections) return -EINVAL;
    for (unsigned i = 0; i < IWL9000_NVM_SECTIONS; ++i) {
        if ((!sections[i].data && sections[i].size) || sections[i].size > IWL9000_NVM_SECTION_MAX)
            return -EBADMSG;
    }
    const struct iwl9000_nvm_section *sw = &sections[IWM_NVM_SECTION_TYPE_SW];
    const struct iwl9000_nvm_section *regulatory = &sections[IWM_NVM_SECTION_TYPE_REGULATORY];
    const struct iwl9000_nvm_section *phy = &sections[IWM_NVM_SECTION_TYPE_PHY_SKU];
    const struct iwl9000_nvm_section *override = &sections[IWM_NVM_SECTION_TYPE_MAC_OVERRIDE];
    const struct iwl9000_nvm_section *hw = &sections[IWM_NVM_SECTION_TYPE_HW_8000];
    if (!sw->size || !regulatory->size || !phy->size || (!override->size && !hw->size))
        return -ENOENT;
    if (sw->size < IWM_N_HW_ADDRS_8000 * 2 + 4 || phy->size < IWM_SKU_8000 * 2 + 4 ||
        (override->size && override->size < IWM_MAC_ADDRESS_OVERRIDE_8000 * 2 + 6))
        return -EBADMSG;
    struct iwl9000_nvm result = {
        .version = iwl9000_get_le32(sw->data),
        .radio = iwl9000_get_le32(phy->data + IWM_RADIO_CFG_8000 * 2),
        .sku = iwl9000_get_le32(phy->data + IWM_SKU_8000 * 2),
        .address_count = iwl9000_get_le32(sw->data + IWM_N_HW_ADDRS_8000 * 2) & 0xfu,
    };
    uint32_t lar_offset = result.version < 0xe39 ? IWM_NVM_LAR_OFFSET_8000_OLD : IWM_NVM_LAR_OFFSET_8000;
    if (regulatory->size < (lar_offset + 1) * 2 || !result.address_count ||
        !(result.sku & (IWM_NVM_SKU_CAP_BAND_24GHZ | IWM_NVM_SKU_CAP_BAND_52GHZ)))
        return -EBADMSG;
    result.lar_enabled = nvm_word(regulatory->data + lar_offset * 2) & IWM_NVM_LAR_ENABLED_8000;
    uint8_t tx = IWM_NVM_RF_CFG_TX_ANT_MSK_8000(result.radio);
    uint8_t rx = IWM_NVM_RF_CFG_RX_ANT_MSK_8000(result.radio);
    result.tx_antennas = (phy_config & IWM_FW_PHY_CFG_TX_CHAIN) >> IWM_FW_PHY_CFG_TX_CHAIN_POS;
    result.rx_antennas = (phy_config & IWM_FW_PHY_CFG_RX_CHAIN) >> IWM_FW_PHY_CFG_RX_CHAIN_POS;
    if (tx) result.tx_antennas &= tx;
    if (rx) result.rx_antennas &= rx;
    if (!result.tx_antennas || !result.rx_antennas) return -EBADMSG;
    const uint8_t *mac = hardware_mac;
    if (!mac_valid(mac))
        mac = override->size ? override->data + IWM_MAC_ADDRESS_OVERRIDE_8000 * 2 : NULL;
    if (!mac_valid(mac)) return -EADDRNOTAVAIL;
    __builtin_memcpy(result.mac, mac, sizeof(result.mac));
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        struct iwl9000_nvm_channel *channel = &result.channels[i];
        channel->number = channel_numbers[i];
        channel->frequency = i == 13 ? 2484 : i < 14 ? 2407 + channel->number * 5 :
                                                                    5000 + channel->number * 5;
        channel->flags = nvm_word(regulatory->data + i * 2);
        uint32_t band = i < 14 ? IWM_NVM_SKU_CAP_BAND_24GHZ : IWM_NVM_SKU_CAP_BAND_52GHZ;
        channel->enabled = (result.sku & band) && (channel->flags & IWM_NVM_CHANNEL_VALID);
    }
    *out = result;
    return 0;
}

/** @copydoc iwl9000_nvm_load */
int iwl9000_nvm_load(struct iwl9000_transport *transport,
                      const struct iwl9000_firmware *firmware, void *scratch,
                      uint32_t capacity, struct iwl9000_nvm *out)
{
    if (out) *out = (struct iwl9000_nvm){0};
    if (!transport || !firmware || !scratch || !out ||
        capacity < IWL9000_NVM_SECTION_MAX || transport->image_type != IWL9000_IMAGE_INIT)
        return -EINVAL;
    __builtin_memset(&transport->nvm_trace, 0, sizeof(transport->nvm_trace));
    uint8_t sw[10] = {0}, phy[8] = {0};
    uint8_t override[8], hw[1], hardware_mac[6] = {0};
    struct iwl9000_nvm_section sections[IWL9000_NVM_SECTIONS] = {0};
    const struct {
        uint16_t type;
        uint8_t *data;
        uint32_t capacity;
    } prefixes[] = {
        {IWM_NVM_SECTION_TYPE_SW, sw, sizeof(sw)},
        {IWM_NVM_SECTION_TYPE_PHY_SKU, phy, sizeof(phy)},
        {IWM_NVM_SECTION_TYPE_MAC_OVERRIDE, override, sizeof(override)},
        {IWM_NVM_SECTION_TYPE_HW_8000, hw, sizeof(hw)},
        /* Read last so the large regulatory section remains in caller scratch. */
        {IWM_NVM_SECTION_TYPE_REGULATORY, scratch, IWL9000_NVM_SECTION_MAX},
    };
    int rc = 0;
    for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        uint32_t size = 0;
        rc = iwl9000_nvm_read_section(transport, prefixes[i].type, scratch, capacity, &size);
        if (rc == -ENOENT || rc == -ENODATA) {
            rc = 0;
            continue;
        }
        if (rc) break;
        transport->nvm_trace.section_sizes[prefixes[i].type] = size;
        if (size > prefixes[i].capacity) size = prefixes[i].capacity;
        __builtin_memmove(prefixes[i].data, scratch, size);
        sections[prefixes[i].type] = (struct iwl9000_nvm_section){prefixes[i].data, size};
    }
    if (!rc) {
        nvm_csr_address(transport, NVM_CSR_MAC_STRAP, hardware_mac);
        if (!mac_valid(hardware_mac)) nvm_csr_address(transport, NVM_CSR_MAC_OTP, hardware_mac);
        transport->nvm_trace.parsing = true;
        transport->nvm_trace.version = iwl9000_get_le32(sw);
        transport->nvm_trace.radio = iwl9000_get_le32(phy + IWM_RADIO_CFG_8000 * 2);
        transport->nvm_trace.sku = iwl9000_get_le32(phy + IWM_SKU_8000 * 2);
        transport->nvm_trace.phy_config = firmware->phy_config;
        transport->nvm_trace.address_count = iwl9000_get_le32(sw + IWM_N_HW_ADDRS_8000 * 2);
        rc = mac_valid(hardware_mac) ?
            iwl9000_nvm_parse(sections, firmware->phy_config, hardware_mac, out) : -EADDRNOTAVAIL;
    }
    __builtin_memset(scratch, 0, IWL9000_NVM_SECTION_MAX);
    return rc;
}
