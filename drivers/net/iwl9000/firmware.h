/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_FIRMWARE_H
#define RELIEFNT_IWL9000_FIRMWARE_H

#include <reliefnt/types.h>

#define IWL9000_FIRMWARE_NAME "iwlwifi-9000-pu-b0-jf-b0-46.ucode"
#define IWL9000_FIRMWARE_LIMIT (4u * 1024u * 1024u)
#define IWL9000_FW_SECTION_MAX 32u
#define IWL9000_FW_COMMAND_MAX 128u
#define IWL9000_FW_BITS_WORDS 8u
#define IWL9000_CPU_SEPARATOR 0xffffccccu
#define IWL9000_PAGING_SEPARATOR 0xaaaabbbbu

enum iwl9000_image_type {
    IWL9000_IMAGE_RUNTIME,
    IWL9000_IMAGE_INIT,
    IWL9000_IMAGE_WOWLAN,
    IWL9000_IMAGE_SNIFFER,
    IWL9000_IMAGE_COUNT,
};

/** @brief Borrowed firmware section with a device address, including separators. */
struct iwl9000_fw_section {
    const uint8_t *data;
    uint32_t address, size;
};

/** @brief Ordered upload sections retained with their immutable source image. */
struct iwl9000_fw_image {
    struct iwl9000_fw_section sections[IWL9000_FW_SECTION_MAX];
    uint32_t count;
    uint32_t cpu_start[2], cpu_count[2];
    /* Index of the paging CSS, or UINT32_MAX when this image is not paged. */
    uint32_t paging_index;
};

/** @brief Parsed API-46 metadata with source-page lifetime owned by the caller. */
struct iwl9000_firmware {
    struct iwl9000_fw_image images[IWL9000_IMAGE_COUNT];
    struct { uint32_t flow, event; } calibration[IWL9000_IMAGE_COUNT];
    uint32_t version[3], flags, phy_config, cpu_count, scan_channels, probe_limit, paging_size;
    uint32_t api[IWL9000_FW_BITS_WORDS], capabilities[IWL9000_FW_BITS_WORDS];
    struct { uint8_t opcode, group, command, notification; } commands[IWL9000_FW_COMMAND_MAX];
    uint32_t command_count;
};

/** @brief Parse an immutable Intel 9000 API-46 TLV image without allocation.
 * @param data Borrowed firmware bytes, required, retained through every consumer.
 * @param size Exact file length, bounded by IWL9000_FIRMWARE_LIMIT.
 * @param out Required exclusive off-stack output, cleared on every failure.
 * @return Zero or EINVAL/ENOEXEC/EFBIG/EOPNOTSUPP/EBADMSG. Checks every TLV,
 * padding, section extent, duplicate command version and required metadata
 * before publication. Unknown TLV types are skipped after bounds validation.
 * Parsing format and version does not authenticate firmware signatures.
 */
int iwl9000_firmware_parse(const void *data, size_t size, struct iwl9000_firmware *out);

/** @brief Query a bounded firmware API bit.
 * @param firmware Validated metadata. @param bit API bit index.
 * @return True only for a represented enabled bit.
 */
bool iwl9000_firmware_api(const struct iwl9000_firmware *firmware, uint32_t bit);

/** @brief Query a bounded firmware capability bit.
 * @param firmware Validated metadata. @param bit Capability bit index.
 * @return True only for a represented enabled bit.
 */
bool iwl9000_firmware_capability(const struct iwl9000_firmware *firmware, uint32_t bit);

/** @brief Find the negotiated version of one firmware command or notification.
 * @param firmware Validated metadata. @param group Firmware command group.
 * @param opcode Firmware opcode. @param notification Select notification version.
 * @param fallback Version for an absent entry or an unknown 99/255 version.
 * @return Reported supported version or fallback for an absent/unknown entry.
 */
uint8_t iwl9000_firmware_command_version(const struct iwl9000_firmware *firmware,
                                        uint8_t group, uint8_t opcode,
                                        bool notification, uint8_t fallback);

/** @brief Select an implemented ADD_STA_KEY layout before advertising CCMP.
 * @param firmware Retained parsed metadata, nullable.
 * @return One or two for supported layouts, zero for an unsupported version
 * or missing metadata. An absent version entry uses the API-46 feature default.
 */
uint8_t iwl9000_firmware_key_version(const struct iwl9000_firmware *firmware);

#endif
