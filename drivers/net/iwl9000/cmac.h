/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_CMAC_H
#define RELIEFNT_IWL9000_CMAC_H

#include <reliefnt/types.h>

/** @brief One borrowed byte range in an AES-CMAC input. */
struct iwl9000_cmac_segment {
    const void *data;
    uint32_t size;
};

/** @brief Compute RFC 4493 AES-128-CMAC with the pinned constant-time BearSSL AES.
 * @param key Required sixteen-byte key. @param segments Borrowed input ranges.
 * @param count Range count, zero permits a null segments pointer.
 * @param out Required sixteen-byte result, unchanged on validation failure.
 * @return Zero or EINVAL. No allocation or input mutation occurs. Key schedules,
 * subkeys and partial blocks are explicitly erased before returning.
 */
int iwl9000_aes_cmac(const uint8_t key[16], const struct iwl9000_cmac_segment *segments,
                       uint32_t count, uint8_t out[16]);

#endif
