/* SPDX-License-Identifier: Apache-2.0 */
#include "firmware.h"
#include "protocol.h"
#include <linux/errno.h>

/** @brief Read an unaligned little-endian firmware scalar.
 * @param bytes Four readable immutable bytes. @return Decoded host scalar.
 */
static uint32_t firmware_u32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

/** @brief Append a bounded borrowed section without overflowing device addresses.
 * @param image Destination upload order. @param bytes TLV payload including address.
 * @param size Payload size. @return Zero or EBADMSG/EFBIG.
 */
static int firmware_section(struct iwl9000_fw_image *image, const uint8_t *bytes, uint32_t size)
{
    if (size < 4) return -EBADMSG;
    if (image->count == IWL9000_FW_SECTION_MAX) return -EFBIG;
    uint32_t address = firmware_u32(bytes), length = size - 4;
    if (address == IWL9000_CPU_SEPARATOR || address == IWL9000_PAGING_SEPARATOR) {
        if (length != 0 && length != 4) return -EBADMSG;
    } else if (!length || (uint64_t)address + length > UINT64_C(0x100000000)) {
        return -EBADMSG;
    }
    image->sections[image->count++] = (struct iwl9000_fw_section){bytes + 4, address, length};
    return 0;
}

/** @brief Decode one API/capability word while accepting repeated feature fragments.
 * @param words Bounded destination bitmap. @param bytes Eight-byte TLV payload.
 * @param size Payload size. @return Zero or EBADMSG/EOPNOTSUPP.
 */
static int firmware_bits(uint32_t *words, const uint8_t *bytes, uint32_t size)
{
    if (size != 8) return -EBADMSG;
    uint32_t index = firmware_u32(bytes);
    if (index >= IWL9000_FW_BITS_WORDS) return -EOPNOTSUPP;
    words[index] |= firmware_u32(bytes + 4);
    return 0;
}

/** @brief Import a command version table after checking exact records and identities.
 * @param firmware Candidate metadata. @param bytes Version records.
 * @param size Exact record bytes. @return Zero or EBADMSG/EFBIG.
 */
static int firmware_commands(struct iwl9000_firmware *firmware, const uint8_t *bytes, uint32_t size)
{
    if (!size || size % 4 || firmware->command_count) return -EBADMSG;
    uint32_t count = size / 4;
    if (count > IWL9000_FW_COMMAND_MAX) return -EFBIG;
    for (uint32_t i = 0; i < count; ++i) {
        for (uint32_t previous = 0; previous < i; ++previous) {
            if (bytes[previous * 4] == bytes[i * 4] &&
                bytes[previous * 4 + 1] == bytes[i * 4 + 1]) return -EBADMSG;
        }
    }
    __builtin_memcpy(firmware->commands, bytes, size);
    firmware->command_count = count;
    return 0;
}

/** @brief Validate CPU upload order and paging extents before hardware access.
 * @param image Mutable parsed section indices, retaining borrowed file bytes.
 * @param paging_size Required paging data length, zero for an unpaged image.
 * @return Zero or EBADMSG/EFBIG for an ambiguous or unrepresentable layout.
 * API-46 INIT images may omit the CPU separator entirely. In that format all
 * sections precede the first CPU completion, matching the transport protocol.
 */
static int firmware_layout(struct iwl9000_fw_image *image, uint32_t paging_size)
{
    image->paging_index = UINT32_MAX;
    if (!image->count) return 0;
    uint32_t position = 0;
    for (unsigned cpu = 0; cpu < 2; ++cpu) {
        image->cpu_start[cpu] = position;
        while (position < image->count) {
            uint32_t address = image->sections[position].address;
            if (address == IWL9000_CPU_SEPARATOR || address == IWL9000_PAGING_SEPARATOR)
                break;
            ++image->cpu_count[cpu];
            ++position;
        }
        if (image->cpu_count[cpu] > 16) return -EFBIG;
        if (position == image->count ||
            image->sections[position].address == IWL9000_PAGING_SEPARATOR)
            break;
        ++position;
        /* An empty CPU group, including adjacent separators, is ambiguous. */
        if (!image->cpu_count[cpu]) return -EBADMSG;
    }
    if (!image->cpu_count[0]) return -EBADMSG;
    if (!paging_size) return position == image->count ? 0 : -EBADMSG;
    if (image->count - position < 3 ||
        image->sections[position].address != IWL9000_PAGING_SEPARATOR)
        return -EBADMSG;
    image->paging_index = ++position;
    const struct iwl9000_fw_section *css = &image->sections[position++];
    const struct iwl9000_fw_section *pages = &image->sections[position++];
    if (css->address == IWL9000_CPU_SEPARATOR || css->address == IWL9000_PAGING_SEPARATOR ||
        !css->size || css->size > IWM_FW_PAGING_SIZE ||
        pages->address == IWL9000_CPU_SEPARATOR || pages->address == IWL9000_PAGING_SEPARATOR ||
        pages->size != paging_size)
        return -EBADMSG;
    if (position < image->count && image->sections[position].address == IWL9000_CPU_SEPARATOR)
        ++position;
    return position == image->count ? 0 : -EBADMSG;
}

/** @brief First immutable payload of one metadata identity, local to parsing. */
struct firmware_metadata {
    const uint8_t *data;
    uint32_t size;
};

/** @brief Check repeated metadata for consistency before overwriting a value.
 * @param metadata First payload for each singleton and each calibration image.
 * @param type Current TLV type. @param bytes Bounded TLV bytes.
 * @param size Actual payload length.
 * @return Zero for a new identity, one for an identical repeat, or EBADMSG for
 * a conflicting repeat. Real API-46 files repeat the scan-channel singleton.
 */
static int firmware_unique(struct firmware_metadata *metadata,
                            uint32_t type, const uint8_t *bytes, uint32_t size)
{
    uint32_t slot = type;
    switch (type) {
    case IWM_UCODE_TLV_DEF_CALIB: {
        if (size != 12) return -EBADMSG;
        uint32_t image = firmware_u32(bytes);
        if (image >= IWL9000_IMAGE_COUNT) return -EBADMSG;
        slot = 64 + image;
        break;
    }
    case IWM_UCODE_TLV_CMD_VERSIONS:
    case IWM_UCODE_TLV_FW_VERSION:
    case IWM_UCODE_TLV_CSCHEME:
    case IWM_UCODE_TLV_FLAGS:
    case IWM_UCODE_TLV_PHY_SKU:
    case IWM_UCODE_TLV_NUM_OF_CPU:
    case IWM_UCODE_TLV_N_SCAN_CHANNELS:
    case IWM_UCODE_TLV_PROBE_MAX_LEN:
    case IWM_UCODE_TLV_PAGING:
        break;
    default:
        return 0;
    }
    struct firmware_metadata *first = &metadata[slot];
    if (first->data)
        return first->size == size && !__builtin_memcmp(first->data, bytes, size) ? 1 : -EBADMSG;
    *first = (struct firmware_metadata){bytes, size};
    return 0;
}

/** @brief Import one size-checked firmware TLV into unpublished metadata.
 * @param firmware Candidate metadata. @param type Intel TLV type.
 * @param bytes Bounded payload. @param size Payload size.
 * @return Zero or negative format/version/bounds errno.
 */
static int firmware_tlv(struct iwl9000_firmware *firmware, uint32_t type,
                         const uint8_t *bytes, uint32_t size)
{
    switch (type) {
    case IWM_UCODE_TLV_SEC_RT:
        return firmware_section(&firmware->images[IWL9000_IMAGE_RUNTIME], bytes, size);
    case IWM_UCODE_TLV_SEC_INIT:
        return firmware_section(&firmware->images[IWL9000_IMAGE_INIT], bytes, size);
    case IWM_UCODE_TLV_SEC_WOWLAN:
        return firmware_section(&firmware->images[IWL9000_IMAGE_WOWLAN], bytes, size);
    case IWM_UCODE_TLV_SEC_RT_USNIFFER:
        return firmware_section(&firmware->images[IWL9000_IMAGE_SNIFFER], bytes, size);
    case IWM_UCODE_TLV_API_CHANGES_SET:
        return firmware_bits(firmware->api, bytes, size);
    case IWM_UCODE_TLV_ENABLED_CAPABILITIES:
        return firmware_bits(firmware->capabilities, bytes, size);
    case IWM_UCODE_TLV_CMD_VERSIONS:
        return firmware_commands(firmware, bytes, size);
    case IWM_UCODE_TLV_DEF_CALIB: {
        if (size != 12) return -EBADMSG;
        uint32_t image = firmware_u32(bytes);
        if (image >= IWL9000_IMAGE_COUNT) return -EBADMSG;
        firmware->calibration[image].flow = firmware_u32(bytes + 4);
        firmware->calibration[image].event = firmware_u32(bytes + 8);
        return 0;
    }
    case IWM_UCODE_TLV_FW_VERSION:
        if (size != 12) return -EBADMSG;
        for (uint32_t i = 0; i < 3; ++i) firmware->version[i] = firmware_u32(bytes + i * 4);
        return 0;
    case IWM_UCODE_TLV_CSCHEME:
        if (!size || (size_t)bytes[0] * sizeof(struct iwm_fw_cipher_scheme) > size - 1)
            return -EBADMSG;
        return 0;
    case IWM_UCODE_TLV_PAN:
        return size ? -EBADMSG : 0;
    case IWM_UCODE_TLV_FLAGS:
        if (!size || size % 4) return -EBADMSG;
        firmware->flags = firmware_u32(bytes);
        return 0;
    case IWM_UCODE_TLV_PHY_SKU:
    case IWM_UCODE_TLV_NUM_OF_CPU:
    case IWM_UCODE_TLV_N_SCAN_CHANNELS:
    case IWM_UCODE_TLV_PROBE_MAX_LEN:
    case IWM_UCODE_TLV_PAGING: {
        if (size != 4) return -EBADMSG;
        uint32_t value = firmware_u32(bytes);
        switch (type) {
        case IWM_UCODE_TLV_PHY_SKU: firmware->phy_config = value; break;
        case IWM_UCODE_TLV_NUM_OF_CPU:
            if (value != 2) return -EOPNOTSUPP;
            firmware->cpu_count = value;
            break;
        case IWM_UCODE_TLV_N_SCAN_CHANNELS:
            if (!value || value > 64) return -EOPNOTSUPP;
            firmware->scan_channels = value;
            break;
        case IWM_UCODE_TLV_PROBE_MAX_LEN:
            if (!value || value > IWM_SCAN_OFFLOAD_PROBE_REQ_SIZE) return -EOPNOTSUPP;
            firmware->probe_limit = value;
            break;
        default:
            if (value > IWM_MAX_PAGING_IMAGE_SIZE || value % IWM_FW_PAGING_SIZE)
                return -EFBIG;
            firmware->paging_size = value;
            break;
        }
        return 0;
    }
    case IWM_UCODE_TLV_SECURE_SEC_RT:
    case IWM_UCODE_TLV_SECURE_SEC_INIT:
    case IWM_UCODE_TLV_SECURE_SEC_WOWLAN:
        return -EOPNOTSUPP;
    default:
        return 0;
    }
}

/** @brief Parse into unpublished caller storage without a firmware-sized stack copy.
 * @param data Immutable firmware bytes. @param size Exact bounded file size.
 * @param candidate Zeroed exclusive output, published only after success.
 * @return Zero or a format/version errno. The public wrapper clears partial output.
 */
static int firmware_parse(const void *data, size_t size, struct iwl9000_firmware *candidate)
{
    if (!data) return -EINVAL;
    if (size > IWL9000_FIRMWARE_LIMIT) return -EFBIG;
    if (size < sizeof(struct iwm_tlv_ucode_header)) return -ENOEXEC;
    const uint8_t *bytes = data;
    if (firmware_u32(bytes) || firmware_u32(bytes + 4) != IWM_TLV_UCODE_MAGIC)
        return -ENOEXEC;
    uint32_t header_version = firmware_u32(bytes + 72);
    if (header_version != 46) return -EOPNOTSUPP;
    candidate->version[0] = header_version;
    struct firmware_metadata metadata[64 + IWL9000_IMAGE_COUNT] = {0};
    size_t position = sizeof(struct iwm_tlv_ucode_header);
    while (position < size) {
        if (size - position < 8) return -EBADMSG;
        uint32_t type = firmware_u32(bytes + position);
        uint32_t length = firmware_u32(bytes + position + 4);
        position += 8;
        size_t padded = ((size_t)length + 3u) & ~(size_t)3u;
        if (padded > size - position) return -EBADMSG;
        int rc = firmware_unique(metadata, type, bytes + position, length);
        if (!rc) rc = firmware_tlv(candidate, type, bytes + position, length);
        if (rc < 0) return rc;
        position += padded;
    }
    for (unsigned i = 0; i < IWL9000_IMAGE_COUNT; ++i) {
        uint32_t paging = (i == IWL9000_IMAGE_RUNTIME || i == IWL9000_IMAGE_SNIFFER) ?
                          candidate->paging_size : 0;
        int rc = firmware_layout(&candidate->images[i], paging);
        if (rc) return rc;
    }
    if (!candidate->images[IWL9000_IMAGE_RUNTIME].count ||
        !candidate->images[IWL9000_IMAGE_INIT].count || !candidate->phy_config ||
        candidate->cpu_count != 2 || !candidate->scan_channels || !candidate->probe_limit ||
        candidate->version[0] != header_version ||
        !iwl9000_firmware_api(candidate, IWM_UCODE_TLV_API_NEW_VERSION) ||
        !iwl9000_firmware_capability(candidate, IWM_UCODE_TLV_CAPA_UMAC_SCAN) ||
        !iwl9000_firmware_capability(candidate, IWM_UCODE_TLV_CAPA_MULTI_QUEUE_RX_SUPPORT))
        return -EOPNOTSUPP;
    return 0;
}

/** @copydoc iwl9000_firmware_parse */
int iwl9000_firmware_parse(const void *data, size_t size, struct iwl9000_firmware *out)
{
    if (!out) return -EINVAL;
    __builtin_memset(out, 0, sizeof(*out));
    int rc = firmware_parse(data, size, out);
    if (rc) __builtin_memset(out, 0, sizeof(*out));
    return rc;
}

/** @copydoc iwl9000_firmware_api */
bool iwl9000_firmware_api(const struct iwl9000_firmware *firmware, uint32_t bit)
{
    return firmware && bit < IWL9000_FW_BITS_WORDS * 32u &&
           (firmware->api[bit / 32u] & (1u << (bit % 32u)));
}

/** @copydoc iwl9000_firmware_capability */
bool iwl9000_firmware_capability(const struct iwl9000_firmware *firmware, uint32_t bit)
{
    return firmware && bit < IWL9000_FW_BITS_WORDS * 32u &&
           (firmware->capabilities[bit / 32u] & (1u << (bit % 32u)));
}

/** @copydoc iwl9000_firmware_command_version */
uint8_t iwl9000_firmware_command_version(const struct iwl9000_firmware *firmware,
                                        uint8_t group, uint8_t opcode,
                                        bool notification, uint8_t fallback)
{
    if (!firmware) return fallback;
    for (uint32_t i = 0; i < firmware->command_count; ++i) {
        if (firmware->commands[i].group != group || firmware->commands[i].opcode != opcode) continue;
        uint8_t version = notification ? firmware->commands[i].notification : firmware->commands[i].command;
        return version == IWM_FW_CMD_VER_UNKNOWN || version == 0xff ? fallback : version;
    }
    return fallback;
}

/** @copydoc iwl9000_firmware_key_version */
uint8_t iwl9000_firmware_key_version(const struct iwl9000_firmware *firmware)
{
    if (!firmware) return 0;
    uint8_t version = iwl9000_firmware_command_version(firmware, IWM_LONG_GROUP,
        IWM_ADD_STA_KEY, false,
        iwl9000_firmware_api(firmware, IWM_UCODE_TLV_API_TKIP_MIC_KEYS) ? 2 : 1);
    return version == 1 || version == 2 ? version : 0;
}
