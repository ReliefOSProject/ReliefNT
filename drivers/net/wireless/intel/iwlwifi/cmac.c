/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/string.h>
#include "cmac.h"
#include "key.h"
#include "bearssl_block.h"
#include <linux/errno.h>

/** @brief Derive the next RFC 4493 subkey without key-dependent branches.
 * @param block Sixteen mutable bytes in most-significant-byte-first order.
 */
static void cmac_double(uint8_t block[16])
{
    uint8_t reduction = (uint8_t)(0u - (block[0] >> 7)) & 0x87u;
    for (unsigned i = 0; i < 15; ++i)
        block[i] = (uint8_t)(block[i] << 1) | (block[i + 1] >> 7);
    block[15] = (uint8_t)(block[15] << 1) ^ reduction;
}

/** @copydoc iwl9000_aes_cmac */
int iwl9000_aes_cmac(const uint8_t key[16], const struct iwl9000_cmac_segment *segments,
                       uint32_t count, uint8_t out[16])
{
    if (!key || !out || (!segments && count)) return -EINVAL;
    for (uint32_t i = 0; i < count; ++i)
        if (!segments[i].data && segments[i].size) return -EINVAL;
    br_aes_ct_cbcenc_keys schedule;
    br_aes_ct_cbcenc_init(&schedule, key, 16);
    uint8_t subkey[16] = {0}, zero[16] = {0};
    br_aes_ct_cbcenc_run(&schedule, zero, subkey, sizeof(subkey));
    cmac_double(subkey);
    uint8_t chain[16] = {0}, block[16] = {0};
    unsigned used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *source = segments[i].data;
        uint32_t remaining = segments[i].size;
        while (remaining) {
            if (used == sizeof(block)) {
                br_aes_ct_cbcenc_run(&schedule, chain, block, sizeof(block));
                used = 0;
            }
            uint32_t bytes = sizeof(block) - used;
            if (bytes > remaining) bytes = remaining;
            __builtin_memcpy(block + used, source, bytes);
            used += bytes;
            source += bytes;
            remaining -= bytes;
        }
    }
    if (used < sizeof(block)) {
        cmac_double(subkey);
        block[used++] = 0x80;
        __builtin_memset(block + used, 0, sizeof(block) - used);
    }
    for (unsigned i = 0; i < sizeof(block); ++i) block[i] ^= subkey[i];
    br_aes_ct_cbcenc_run(&schedule, chain, block, sizeof(block));
    __builtin_memcpy(out, block, sizeof(block));
    memzero_explicit(&schedule, sizeof(schedule));
    memzero_explicit(subkey, sizeof(subkey));
    memzero_explicit(chain, sizeof(chain));
    memzero_explicit(block, sizeof(block));
    memzero_explicit(zero, sizeof(zero));
    return 0;
}
