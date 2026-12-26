/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_NVM_H
#define RELIEFNT_IWL9000_NVM_H

#include "transport.h"

#define IWL9000_NVM_SECTION_MAX 32768u
#define IWL9000_NVM_CHANNELS 51u

/** @brief Borrowed raw NVM section, empty when the firmware reports it absent. */
struct iwl9000_nvm_section {
    const uint8_t *data;
    uint32_t size;
};

/** @brief One extended-NVM channel with the unmodified hardware restrictions. */
struct iwl9000_nvm_channel {
    uint16_t number, frequency, flags;
    bool enabled;
};

/** @brief Checked station identity and radio limits copied out of raw NVM.
 * Channel flags retain the NVM restrictions. LAR-enabled radios additionally
 * require the firmware's regulatory profile before any active transmission.
 */
struct iwl9000_nvm {
    uint32_t version, radio, sku;
    uint8_t mac[6], address_count, tx_antennas, rx_antennas;
    bool lar_enabled;
    struct iwl9000_nvm_channel channels[IWL9000_NVM_CHANNELS];
};

/** @brief Read one NVM cache section with strictly advancing 2-KiB requests.
 * @param transport Command-ready INIT firmware, owned by its service worker.
 * @param section Extended NVM section number below IWL9000_NVM_SECTIONS.
 * @param data Required writable storage for IWL9000_NVM_SECTION_MAX bytes.
 * @param capacity Writable byte capacity, at least IWL9000_NVM_SECTION_MAX.
 * @param out_size Required complete section length, zero on every failure.
 * @return Zero, ENOENT for an absent/empty section, EINVAL for bad arguments,
 * EBADMSG for malformed lengths/identity/status, ENODATA for an NVM error, or a
 * transport errno. A status-one end marker is accepted after complete chunks.
 * Error replies may echo the requested length without carrying data. Their
 * status is checked before interpreting that field as a successful data size.
 * No OTP or EEPROM writes are performed. Failed reads clear the output range.
 * Retains the last request and bounded response header in transport diagnostics.
 * Emits each request entry and the section result through the optional logger.
 */
int iwl9000_nvm_read_section(struct iwl9000_transport *transport, uint16_t section,
                              void *data, uint32_t capacity, uint32_t *out_size);

/** @brief Parse bounded extended NVM into a single atomically published result.
 * @param sections Required table of IWL9000_NVM_SECTIONS borrowed sections.
 * @param phy_config Validated firmware PHY bits used to intersect antenna masks.
 * @param hardware_mac Optional six-byte hardware identity. A usable address
 * takes precedence over the MAC override section, as required by Intel 9000.
 * @param out Required copied result, cleared on failure.
 * @return Zero, ENOENT for missing sections, EBADMSG for a truncated/invalid
 * layout, EADDRNOTAVAIL for an unusable MAC, or EINVAL for bad arguments.
 * Reads little-endian fields without requiring alignment, retains both NVM
 * and SKU channel restrictions and never authorizes an active LAR channel.
 */
int iwl9000_nvm_parse(const struct iwl9000_nvm_section *sections, uint32_t phy_config,
                       const uint8_t *hardware_mac, struct iwl9000_nvm *out);

/** @brief Collect required NVM sections and publish a checked radio identity.
 * @param transport Exclusive command-ready INIT transport.
 * @param firmware Parsed retained metadata providing the PHY antenna limits.
 * @param scratch Required off-stack IWL9000_NVM_SECTION_MAX-byte read buffer.
 * @param capacity Writable scratch capacity, at least IWL9000_NVM_SECTION_MAX.
 * @param out Required copied result, cleared on failure.
 * @return Zero or validation, section, MAC or transport errno.
 * Reads SW, PHY_SKU, regulatory, MAC override and HW cache sections. Only the
 * small prefixes consumed by the parser are retained locally. The regulatory
 * section is read last and parsed directly in caller scratch. Firmware rejection
 * leaves a section absent, and parsing still requires every mandatory section.
 * Intel 9000 identity is read directly from the STRAP CSR pair at 0x388/0x38c,
 * falling back to the OTP CSR pair at 0x380/0x384 when unusable. Invalid CSR
 * identities fail with EADDRNOTAVAIL. Scratch is cleared after valid admission
 * on every exit. No NVM writes or indirect MAC accesses are performed.
 * Retains section sizes and non-identifying PHY metadata for failure diagnostics.
 */
int iwl9000_nvm_load(struct iwl9000_transport *transport,
                      const struct iwl9000_firmware *firmware, void *scratch,
                      uint32_t capacity, struct iwl9000_nvm *out);

#endif
