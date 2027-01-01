/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_REGULATORY_H
#define RELIEFNT_IWL9000_REGULATORY_H

#include "nvm.h"

/** @brief Validated current geographic profile in extended-NVM channel order.
 * NVM remains immutable. LAR firmware supplies current geographic flags,
 * constrained by the hardware SKU bands. A failed refresh clears readiness.
 */
struct iwl9000_regulatory {
    struct iwl9000_nvm_channel channels[IWL9000_NVM_CHANNELS];
    uint8_t alpha2[2], source, capability;
    uint16_t geo_info;
    bool ready;
};

/** @brief Decode a complete MCC reply before publishing its channel permissions.
 * @param nvm Checked immutable radio/SKU identity and channel geometry.
 * @param data Borrowed reply, potentially unaligned.
 * @param size Exact payload bytes.
 * @param version MCC response ABI, one through three.
 * @param out Required exclusive output, cleared on every failure.
 * @return Zero or EINVAL/EOPNOTSUPP/EBADMSG/EACCES/EAGAIN. Checks the complete
 * variable-length extent, firmware status, source and applied country. The
 * firmware's zero MCC world-domain workaround is normalized to ASCII 00.
 * Unrepresented channels and SKU-disabled bands remain disabled. No I/O.
 */
int iwl9000_regulatory_parse(const struct iwl9000_nvm *nvm, const void *data,
                               uint32_t size, uint8_t version,
                               struct iwl9000_regulatory *out);

/** @brief Obtain the firmware's current LAR profile or copy the fixed NVM profile.
 * @param transport Exclusive command-ready runtime transport.
 * @param firmware Validated API/capability metadata.
 * @param nvm Checked immutable hardware identity.
 * @param out Required exclusive output, cleared before refresh.
 * @return Zero or validation, unsupported-version, profile or command errno.
 * LAR queries use ZZ/GET_CURRENT and publish only a completely checked reply.
 * Fixed-profile NVM is used only when NVM explicitly disables LAR. No channel
 * is admitted using a stale profile after a failed command or malformed reply.
 */
int iwl9000_regulatory_load(struct iwl9000_transport *transport,
                              const struct iwl9000_firmware *firmware,
                              const struct iwl9000_nvm *nvm,
                              struct iwl9000_regulatory *out);

/** @brief Apply a firmware-requested LAR country/source and validate its reply.
 * @param transport Exclusive command-ready runtime transport.
 * @param firmware Validated API/capability metadata.
 * @param nvm Immutable NVM identity and band limits.
 * @param mcc Two ASCII country bytes in big-endian character order, or ZZ to query.
 * @param source Defined firmware MCC source, excluding the reserved value.
 * @param out Required exclusive result, cleared before request and on failure.
 * @return Zero or validation, fixed-profile, command or reply errno. The applied
 * country may differ when firmware retains a higher-priority source. A fixed
 * NVM profile accepts only the ZZ query. No stale permissions survive failure.
 */
int iwl9000_regulatory_update(struct iwl9000_transport *transport,
                                const struct iwl9000_firmware *firmware, const struct iwl9000_nvm *nvm,
                                uint16_t mcc, uint8_t source, struct iwl9000_regulatory *out);

#endif
